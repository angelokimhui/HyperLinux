package com.angelokimhui.hyperlinux;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.function.Consumer;

/** Runs root shell commands through the device's temporary-root `su`. */
final class RootShell {
    private RootShell() {}

    static int run(String command, Consumer<String> log) {
        if (log != null) {
            log.accept("\n$ su -c " + command + "\n");
        }
        Process process = null;
        try {
            ProcessBuilder pb = new ProcessBuilder("su", "-c", command);
            pb.redirectErrorStream(true);
            process = pb.start();
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(process.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    if (log != null) {
                        log.accept(line + "\n");
                    }
                }
            }
            return process.waitFor();
        } catch (Exception e) {
            if (log != null) {
                log.accept("root shell error: " + e + "\n");
            }
            return -1;
        } finally {
            if (process != null) {
                process.destroy();
            }
        }
    }

    static boolean exists(String path) {
        return run("test -e " + shellQuote(path), null) == 0;
    }

    static String capture(String command) {
        Process process = null;
        try {
            ProcessBuilder pb = new ProcessBuilder("su", "-c", command);
            pb.redirectErrorStream(true);
            process = pb.start();
            StringBuilder out = new StringBuilder();
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(process.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    out.append(line).append('\n');
                }
            }
            process.waitFor();
            return out.toString().trim();
        } catch (Exception e) {
            return "";
        } finally {
            if (process != null) {
                process.destroy();
            }
        }
    }

    static String shellQuote(String value) {
        return "'" + value.replace("'", "'\\''") + "'";
    }
}
