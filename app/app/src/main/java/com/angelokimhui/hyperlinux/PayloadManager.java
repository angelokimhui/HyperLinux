package com.angelokimhui.hyperlinux;

import android.content.Context;
import android.content.SharedPreferences;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.HashMap;
import java.util.Map;
import java.util.function.Consumer;

/**
 * Installs/updates the HyperLinux stage from this repo's rolling GitHub
 * release, applying the APK's bundled scripts/custom configs first and then
 * downloading + SHA-256-verifying the latest compiled payloads.
 */
final class PayloadManager {
    static final String REPO = "angelokimhui/HyperLinux";
    static final String CHANNEL = "ci-latest";
    static final String STAGE = "/data/local/tmp/hyperlinux";
    static final String CTL = STAGE + "/scripts/hyperlinux-ctl.sh";
    static final String ASSET_ROOTFS = "hyperlinux-rootfs-arm64.tar.zst";
    static final String ASSET_SCRIPTS = "hyperlinux-scripts-custom-arm64.tar.gz";
    static final String ASSET_HELPERS = "hyperlinux-helpers-arm64.tar.gz";
    static final String ASSET_DENIALD = "hyperlinux-deniald-arm64";
    static final String ASSET_MESA = "hyperlinux-mesa-kgsl-arm64.tar.zst";

    private final Context context;

    PayloadManager(Context context) {
        this.context = context;
    }

    static final class Asset {
        String name;
        String url;
        long size;
        String digest;
    }

    static final class Release {
        String tag;
        String htmlUrl;
        final Map<String, Asset> assets = new HashMap<>();
    }

    interface Progress {
        void status(String text);
        void log(String text);
    }

    static final class Result {
        final int code;
        final String message;

        Result(int code, String message) {
            this.code = code;
            this.message = message;
        }
    }

    /** Full "Install / Update from GitHub" workflow. Runs on a worker thread. */
    Result installOrUpdate(Progress p) {
        p.status("Checking root...");
        if (RootShell.run("id -u", p::log) != 0) {
            return new Result(1, "Root is not available. Enable temporary root and retry.");
        }

        p.status("Installing bundled scripts and configs...");
        try {
            installBundledAssets(p);
        } catch (Exception e) {
            p.log("bundled asset error: " + e + "\n");
            return new Result(1, "Could not install bundled APK assets.");
        }

        p.status("Fetching latest GitHub release...");
        Release rel = null;
        try {
            rel = fetchLatestRelease(p);
        } catch (Exception e) {
            p.log("GitHub release fetch failed: " + e + "\n");
        }
        if (rel == null) {
            boolean haveRootfs = RootShell.exists(STAGE + "/rootfs/bin/sh");
            if (haveRootfs) {
                p.log("WARNING: GitHub release unavailable; keeping existing stage/rootfs.\n");
                p.status("Offline: existing stage kept, preflight check...");
                runCheck(p);
                return new Result(0, "Release unavailable; using existing stage (offline).");
            }
            return new Result(1, "Could not fetch GitHub release and no rootfs is installed.");
        }

        p.log("Release: " + rel.tag + " (" + rel.htmlUrl + ")\n");
        StringBuilder summary = new StringBuilder();
        summary.append("Release: ").append(rel.tag).append('\n');

        File cache = new File(context.getCacheDir(), "payloads");
        if (!cache.exists() && !cache.mkdirs()) {
            return new Result(1, "Cannot create payload cache.");
        }

        try {
            // 1. Latest scripts + custom configs overlay (small).
            Asset scripts = rel.assets.get(ASSET_SCRIPTS);
            if (scripts != null) {
                p.status("Downloading scripts/custom overlay...");
                File f = downloadAsset(rel, scripts, cache, p);
                p.status("Extracting scripts/custom overlay...");
                String cmd = "set -e\nS=" + STAGE + "\n"
                        + "tar -xzf " + q(f) + " -C \"$S\"\n"
                        + "chmod 755 \"$S\"/scripts/*.sh 2>/dev/null || true\n"
                        + "for d in \"$S\"/custom/*/bin; do [ -d \"$d\" ] && chmod 755 \"$d\"/* 2>/dev/null || true; done\n"
                        + "chmod 755 \"$S\"/custom/rootfs/*.py \"$S\"/custom/rootfs/hyperlinux-network-status \"$S\"/custom/rootfs/*.sh 2>/dev/null || true\n";
                if (RootShell.run(cmd, p::log) != 0) {
                    throw new IOException("scripts/custom extraction failed");
                }
                summary.append("scripts/custom: ").append(scripts.name).append('\n');
            } else {
                p.log("note: release has no " + ASSET_SCRIPTS + " (using APK-bundled scripts/custom)\n");
            }

            // 2. Latest compiled Android helper binaries.
            Asset helpers = rel.assets.get(ASSET_HELPERS);
            if (helpers != null) {
                p.status("Downloading compiled helpers...");
                File f = downloadAsset(rel, helpers, cache, p);
                p.status("Extracting compiled helpers...");
                String cmd = "set -e\nS=" + STAGE + "\n"
                        + "tar -xzf " + q(f) + " -C \"$S\"\n"
                        + "for d in \"$S\"/custom/*/bin; do [ -d \"$d\" ] && chmod 755 \"$d\"/* 2>/dev/null || true; done\n";
                if (RootShell.run(cmd, p::log) != 0) {
                    throw new IOException("helpers extraction failed");
                }
                summary.append("helpers: ").append(helpers.name).append('\n');
            } else {
                p.log("note: release has no " + ASSET_HELPERS + " (using APK-bundled helpers)\n");
            }

            // 3. Rootfs image (only on fresh install or when release marker changes).
            boolean haveRootfs = RootShell.exists(STAGE + "/rootfs/bin/sh");
            String marker = RootShell.capture("cat " + q(STAGE + "/rootfs/.hyperlinux-release-id") + " 2>/dev/null").trim();
            Asset rootfsAsset = rel.assets.get(ASSET_ROOTFS);
            String assetMarker = rootfsAsset == null ? "" : markerFor(rootfsAsset);
            if (rootfsAsset == null) {
                if (!haveRootfs) {
                    throw new IOException("release has no " + ASSET_ROOTFS + " asset yet; cannot install rootfs");
                }
                p.log("note: release has no " + ASSET_ROOTFS + "; keeping existing rootfs\n");
            } else if (!haveRootfs) {
                p.status("Downloading Debian rootfs (" + humanSize(rootfsAsset.size) + ")...");
                File f = downloadAsset(rel, rootfsAsset, cache, p);
                p.status("Extracting rootfs (this can take several minutes)...");
                String cmd = "set -e\nS=" + STAGE + "\n"
                        + "rm -rf \"$S/rootfs.new\" \"$S/rootfs.old\"\n"
                        + "mkdir -p \"$S/rootfs.new\"\n"
                        + "tar -xZf " + q(f) + " -C \"$S/rootfs.new\"\n"
                        + "printf '%s\\n' " + q(assetMarker) + " > \"$S/rootfs.new/.hyperlinux-release-id\"\n"
                        + "chmod 755 \"$S/rootfs.new\"\n"
                        + "[ -d \"$S/rootfs\" ] && mv \"$S/rootfs\" \"$S/rootfs.old\"\n"
                        + "mv \"$S/rootfs.new\" \"$S/rootfs\"\n"
                        + "rm -rf \"$S/rootfs.old\"\n";
                if (RootShell.run(cmd, p::log) != 0) {
                    throw new IOException("rootfs extraction failed");
                }
                summary.append("rootfs: installed ").append(assetMarker).append('\n');
            } else if (!assetMarker.equals(marker)) {
                p.log("note: existing rootfs marker '" + marker + "' differs from release '" + assetMarker
                        + "'; keeping existing rootfs (use Uninstall stage, then Install / Update to replace it)\n");
                summary.append("rootfs: kept existing\n");
            } else {
                p.log("rootfs already matches release (" + assetMarker + ")\n");
                summary.append("rootfs: up to date\n");
            }

            // 4. Patched deniald overlay from CI (latest compiled compositor).
            Asset deniald = rel.assets.get(ASSET_DENIALD);
            if (deniald != null) {
                p.status("Downloading patched deniald...");
                File f = downloadAsset(rel, deniald, cache, p);
                p.status("Installing patched deniald...");
                String cmd = "set -e\nS=" + STAGE + "\n"
                        + "[ -x \"$S/rootfs/usr/bin/deniald\" ] || { echo 'rootfs deniald missing' >&2; exit 1; }\n"
                        + "mkdir -p \"$S/rootfs/root/denial-debian-backup\"\n"
                        + "[ -e \"$S/rootfs/root/denial-debian-backup/deniald\" ] || cp -a \"$S/rootfs/usr/bin/deniald\" \"$S/rootfs/root/denial-debian-backup/deniald\"\n"
                        + "cp -f " + q(f) + " \"$S/rootfs/usr/bin/deniald\"\n"
                        + "chmod 755 \"$S/rootfs/usr/bin/deniald\"\n";
                if (RootShell.run(cmd, p::log) != 0) {
                    throw new IOException("deniald install failed");
                }
                summary.append("deniald: ").append(deniald.name).append('\n');
            } else {
                p.log("note: release has no " + ASSET_DENIALD + " (rootfs compositor kept)\n");
            }

            // 5. Optional Mesa-kgsl payload (rootfs image already includes it;
            //    keep a stage copy for preflight/status and future overlays).
            Asset mesa = rel.assets.get(ASSET_MESA);
            if (mesa != null) {
                p.status("Downloading Mesa-kgsl payload...");
                File f = downloadAsset(rel, mesa, cache, p);
                String cmd = "set -e\nS=" + STAGE + "\n"
                        + "rm -rf \"$S/mesa-kgsl.new\"\n"
                        + "mkdir -p \"$S/mesa-kgsl.new\"\n"
                        + "tar -xZf " + q(f) + " -C \"$S/mesa-kgsl.new\"\n"
                        + "rm -rf \"$S/mesa-kgsl\"\n"
                        + "mv \"$S/mesa-kgsl.new\" \"$S/mesa-kgsl\"\n";
                if (RootShell.run(cmd, p::log) != 0) {
                    p.log("warning: Mesa-kgsl overlay extraction failed; rootfs Mesa kept\n");
                } else {
                    summary.append("mesa-kgsl: ").append(mesa.name).append('\n');
                }
            }

            // Record install info in stage and app preferences.
            String info = "release=" + rel.tag + "\n"
                    + "repo=" + REPO + "\n"
                    + "updated=" + System.currentTimeMillis() + "\n"
                    + summary;
            String cmd = "mkdir -p " + q(STAGE) + " && cat > " + q(STAGE + "/install.properties") + " <<'EOF'\n"
                    + info + "EOF\n";
            RootShell.run(cmd, p::log);

            SharedPreferences prefs = context.getSharedPreferences("hyperlinux", Context.MODE_PRIVATE);
            prefs.edit()
                    .putString("installed_release", rel.tag)
                    .putLong("last_install", System.currentTimeMillis())
                    .apply();

            p.status("Install complete; running preflight check...");
            runCheck(p);
            p.log("\nInstall/Update finished (" + rel.tag + ").\n" + summary);
            return new Result(0, "Installed/updated from " + rel.tag + ".");
        } catch (Exception e) {
            p.log("install error: " + e + "\n");
            p.status("Install/Update failed. See logs.");
            return new Result(1, "Install/Update failed: " + e.getMessage());
        }
    }

    Result uninstall(Progress p) {
        p.status("Uninstalling HyperLinux stage...");
        String cmd = "if [ -x " + q(CTL) + " ]; then sh " + q(CTL) + " uninstall; else "
                + "for m in run dev/pts mnt/host sys proc dev; do while grep -Fq \" " + STAGE + "/rootfs/$m \" /proc/mounts 2>/dev/null; do umount \""
                + STAGE + "/rootfs/$m\" 2>/dev/null || break; done; done; rm -rf " + q(STAGE) + "; echo uninstall=done; fi";
        int code = RootShell.run(cmd, p::log);
        deleteRecursively(new File(context.getCacheDir(), "payloads"));
        if (code == 0) {
            context.getSharedPreferences("hyperlinux", Context.MODE_PRIVATE).edit().clear().apply();
            p.status("Uninstalled. HyperOS was not modified.");
            return new Result(0, "Stage removed. You can now uninstall the app normally.");
        }
        p.status("Uninstall failed. See logs.");
        return new Result(1, "Uninstall failed (exit " + code + ").");
    }

    private void runCheck(Progress p) {
        RootShell.run("sh " + q(CTL) + " check 2>&1", p::log);
    }

    private void installBundledAssets(Progress p) throws IOException {
        File bootstrap = new File(context.getFilesDir(), "bootstrap");
        deleteRecursively(bootstrap);
        File scripts = new File(bootstrap, "scripts");
        File custom = new File(bootstrap, "custom");
        copyAssetDir("scripts", scripts);
        copyAssetDir("custom", custom);
        String cmd = "set -e\nS=" + STAGE + "\n"
                + "mkdir -p \"$S/scripts\" \"$S/custom\" \"$S/logs\" \"$S/config\" \"$S/markers\"\n"
                + "rm -rf \"$S/scripts.new\" \"$S/custom.new\"\n"
                + "mkdir -p \"$S/scripts.new\" \"$S/custom.new\"\n"
                + "cp -a " + q(scripts.getAbsolutePath()) + "/. \"$S/scripts.new/\"\n"
                + "cp -a " + q(custom.getAbsolutePath()) + "/. \"$S/custom.new/\"\n"
                + "rm -rf \"$S/scripts\" \"$S/custom\"\n"
                + "mv \"$S/scripts.new\" \"$S/scripts\"\n"
                + "mv \"$S/custom.new\" \"$S/custom\"\n"
                + "chmod 755 \"$S\"/scripts/*.sh 2>/dev/null || true\n"
                + "for d in \"$S\"/custom/*/bin; do [ -d \"$d\" ] && chmod 755 \"$d\"/* 2>/dev/null || true; done\n"
                + "chmod 755 \"$S\"/custom/rootfs/*.py \"$S\"/custom/rootfs/hyperlinux-network-status \"$S\"/custom/rootfs/*.sh 2>/dev/null || true\n";
        if (RootShell.run(cmd, p::log) != 0) {
            throw new IOException("root copy of bundled assets failed");
        }
    }

    private void copyAssetDir(String assetPath, File dest) throws IOException {
        String[] children = context.getAssets().list(assetPath);
        if (children == null || children.length == 0) {
            File parent = dest.getParentFile();
            if (parent != null && !parent.exists() && !parent.mkdirs()) {
                throw new IOException("cannot create " + parent);
            }
            try (InputStream in = context.getAssets().open(assetPath);
                 OutputStream out = new FileOutputStream(dest)) {
                byte[] buf = new byte[16384];
                int n;
                while ((n = in.read(buf)) > 0) {
                    out.write(buf, 0, n);
                }
            }
            return;
        }
        if (!dest.exists() && !dest.mkdirs()) {
            throw new IOException("cannot create " + dest);
        }
        for (String child : children) {
            copyAssetDir(assetPath + "/" + child, new File(dest, child));
        }
    }

    private Release fetchLatestRelease(Progress p) throws Exception {
        String[] urls = {
                "https://api.github.com/repos/" + REPO + "/releases/tags/" + CHANNEL,
                "https://api.github.com/repos/" + REPO + "/releases/latest"
        };
        for (String url : urls) {
            HttpURLConnection c = open(url);
            try {
                int code = c.getResponseCode();
                if (code != 200) {
                    p.log("GitHub " + url + " -> HTTP " + code + "\n");
                    continue;
                }
                String body = readAll(c.getInputStream());
                JSONObject obj = new JSONObject(body);
                Release rel = new Release();
                rel.tag = obj.optString("tag_name", CHANNEL);
                rel.htmlUrl = obj.optString("html_url", "");
                JSONArray arr = obj.optJSONArray("assets");
                if (arr != null) {
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject a = arr.getJSONObject(i);
                        Asset asset = new Asset();
                        asset.name = a.optString("name");
                        asset.url = a.optString("browser_download_url");
                        asset.size = a.optLong("size", 0);
                        asset.digest = a.optString("digest", "");
                        if (!asset.name.isEmpty() && !asset.url.isEmpty()) {
                            rel.assets.put(asset.name, asset);
                        }
                    }
                }
                p.log("Found release " + rel.tag + " with " + rel.assets.size() + " asset(s)\n");
                return rel;
            } finally {
                c.disconnect();
            }
        }
        return null;
    }

    private File downloadAsset(Release rel, Asset asset, File dir, Progress p) throws Exception {
        String expected = null;
        Asset side = rel.assets.get(asset.name + ".sha256");
        if (side != null) {
            try {
                String text = downloadText(side.url);
                expected = firstHexToken(text);
            } catch (Exception e) {
                p.log("warning: could not fetch " + side.name + ": " + e + "\n");
            }
        }
        if (expected == null && asset.digest != null && asset.digest.startsWith("sha256:")) {
            expected = asset.digest.substring("sha256:".length()).trim();
        }
        if (expected == null) {
            p.log("warning: no published sha256 for " + asset.name + "; installing without checksum verification\n");
        }

        File tmp = new File(dir, asset.name + ".part");
        File out = new File(dir, asset.name);
        deleteRecursively(tmp);
        HttpURLConnection c = open(asset.url);
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        long total = 0;
        long lastLog = 0;
        long start = System.currentTimeMillis();
        try {
            int code = c.getResponseCode();
            if (code != 200) {
                throw new IOException("HTTP " + code + " for " + asset.name);
            }
            try (InputStream in = c.getInputStream();
                 OutputStream os = new FileOutputStream(tmp)) {
                byte[] buf = new byte[128 * 1024];
                int n;
                while ((n = in.read(buf)) > 0) {
                    os.write(buf, 0, n);
                    md.update(buf, 0, n);
                    total += n;
                    long now = System.currentTimeMillis();
                    if (now - lastLog > 700) {
                        lastLog = now;
                        double secs = Math.max(0.1, (now - start) / 1000.0);
                        p.status("Downloading " + asset.name + ": " + humanSize(total) + " / "
                                + humanSize(asset.size) + " (" + humanSize((long) (total / secs)) + "/s)");
                        p.log("download " + asset.name + ": " + total + "/" + asset.size + " bytes\n");
                    }
                }
            }
        } finally {
            c.disconnect();
        }

        String actual = hex(md.digest());
        if (expected != null && !expected.equalsIgnoreCase(actual)) {
            deleteRecursively(tmp);
            throw new IOException("sha256 mismatch for " + asset.name + ": expected " + expected + " got " + actual);
        }
        p.log("verified " + asset.name + " sha256=" + actual + " (" + total + " bytes)\n");
        if (out.exists() && !out.delete()) {
            throw new IOException("cannot replace " + out);
        }
        if (!tmp.renameTo(out)) {
            throw new IOException("cannot rename " + tmp + " -> " + out);
        }
        return out;
    }

    private String downloadText(String url) throws Exception {
        HttpURLConnection c = open(url);
        try {
            int code = c.getResponseCode();
            if (code != 200) {
                throw new IOException("HTTP " + code);
            }
            return readAll(c.getInputStream());
        } finally {
            c.disconnect();
        }
    }

    private HttpURLConnection open(String url) throws Exception {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setInstanceFollowRedirects(true);
        c.setConnectTimeout(20000);
        c.setReadTimeout(60000);
        c.setRequestProperty("User-Agent", "HyperLinux-Android/" + CHANNEL);
        c.setRequestProperty("Accept", "application/vnd.github+json, application/octet-stream");
        return c;
    }

    private static String readAll(InputStream in) throws IOException {
        StringBuilder sb = new StringBuilder();
        try (BufferedReader r = new BufferedReader(new InputStreamReader(in, StandardCharsets.UTF_8))) {
            String line;
            while ((line = r.readLine()) != null) {
                sb.append(line).append('\n');
            }
        }
        return sb.toString();
    }

    private static String firstHexToken(String text) {
        for (String token : text.trim().split("\\s+")) {
            if (token.matches("[0-9a-fA-F]{64}")) {
                return token.toLowerCase();
            }
        }
        return null;
    }

    private static String hex(byte[] bytes) {
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            sb.append(String.format("%02x", b & 0xff));
        }
        return sb.toString();
    }

    private static String markerFor(Asset a) {
        String marker = (a.digest != null && !a.digest.isEmpty())
                ? a.digest.replace("sha256:", "sha256-")
                : "asset-" + a.name.hashCode() + "-" + a.size;
        return marker.replaceAll("[^A-Za-z0-9._-]", "_");
    }

    private static String humanSize(long bytes) {
        if (bytes <= 0) {
            return "?";
        }
        if (bytes < 1024) {
            return bytes + " B";
        }
        double kb = bytes / 1024.0;
        if (kb < 1024) {
            return String.format("%.1f KB", kb);
        }
        double mb = kb / 1024.0;
        if (mb < 1024) {
            return String.format("%.1f MB", mb);
        }
        return String.format("%.2f GB", mb / 1024.0);
    }

    private static String q(File f) {
        return RootShell.shellQuote(f.getAbsolutePath());
    }

    private static String q(String s) {
        return RootShell.shellQuote(s);
    }

    private static void deleteRecursively(File f) {
        if (f == null || !f.exists()) {
            return;
        }
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) {
                for (File c : children) {
                    deleteRecursively(c);
                }
            }
        }
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }
}
