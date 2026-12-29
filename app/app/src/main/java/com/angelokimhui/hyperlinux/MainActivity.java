package com.angelokimhui.hyperlinux;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.method.ScrollingMovementMethod;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * HyperLinux launcher: standalone Android app that ships the Debian arm64 rootfs
 * and Mesa-kgsl runtime payloads, installs bundled root scripts into the stage,
 * and controls the Linux session without requiring Termux.
 */
public class MainActivity extends Activity {
    private static final String STAGE = "/data/local/tmp/hyperlinux";
    private static final String CTL = STAGE + "/scripts/hyperlinux-ctl.sh";
    private static final int BG = Color.rgb(14, 17, 22);
    private static final int CARD = Color.rgb(24, 29, 38);
    private static final int TEXT = Color.rgb(236, 239, 244);
    private static final int MUTED = Color.rgb(154, 163, 178);
    private static final int ACCENT = Color.rgb(255, 105, 0);

    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final Handler main = new Handler(Looper.getMainLooper());
    private final StringBuilder logBuffer = new StringBuilder();

    private TextView statusView;
    private TextView logView;
    private Button switchButton;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
        appendLog("HyperLinux scaffold ready.\nStage: " + STAGE + "\n");
        updateStatus("Idle — install scripts, then run a readiness check.");
    }

    private View buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(20), dp(28), dp(20), dp(20));
        root.setBackgroundColor(BG);

        TextView title = new TextView(this);
        title.setText("HyperLinux");
        title.setTextColor(TEXT);
        title.setTextSize(30);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView subtitle = new TextView(this);
        subtitle.setText("Debian 13 arm64 · Denial WM · native kernel");
        subtitle.setTextColor(ACCENT);
        subtitle.setTextSize(14);
        subtitle.setPadding(0, dp(2), 0, dp(16));
        root.addView(subtitle);

        statusView = new TextView(this);
        statusView.setTextColor(TEXT);
        statusView.setTextSize(15);
        statusView.setBackgroundColor(CARD);
        statusView.setPadding(dp(14), dp(12), dp(14), dp(12));
        root.addView(statusView, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        root.addView(buttonRow(
                button("Install scripts", v -> installScripts()),
                button("Check", v -> runCtl("check", "Check"))));

        root.addView(buttonRow(
                button("Switch to Linux", v -> confirmSwitch()),
                button("Return to HyperOS", v -> runCtl("return", "Return"))));

        root.addView(buttonRow(
                button("Stage info", v -> runCtl("info", "Stage info")),
                button("Clear logs", v -> clearLogs())));

        TextView logsLabel = new TextView(this);
        logsLabel.setText("LOGS");
        logsLabel.setTextColor(MUTED);
        logsLabel.setTextSize(12);
        logsLabel.setTypeface(Typeface.DEFAULT_BOLD);
        logsLabel.setPadding(0, dp(18), 0, dp(6));
        root.addView(logsLabel);

        logView = new TextView(this);
        logView.setTextColor(TEXT);
        logView.setTextSize(12);
        logView.setTypeface(Typeface.MONOSPACE);
        logView.setBackgroundColor(CARD);
        logView.setPadding(dp(12), dp(10), dp(12), dp(10));
        logView.setMovementMethod(new ScrollingMovementMethod());
        logView.setTextIsSelectable(true);
        ScrollView logScroll = new ScrollView(this);
        logScroll.setFillViewport(true);
        logScroll.addView(logView);
        LinearLayout.LayoutParams logParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
        logParams.topMargin = dp(4);
        root.addView(logScroll, logParams);

        return root;
    }

    private LinearLayout buttonRow(Button left, Button right) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        lp.setMargins(dp(3), dp(8), dp(3), dp(8));
        row.addView(left, lp);
        row.addView(right, new LinearLayout.LayoutParams(lp));
        return row;
    }

    private Button button(String label, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextColor(TEXT);
        b.setBackgroundColor(CARD);
        b.setOnClickListener(listener);
        return b;
    }

    private void confirmSwitch() {
        new AlertDialog.Builder(this)
                .setTitle("Switch to Linux?")
                .setMessage("HyperOS userspace will stop for this session. Hold Volume Up + Volume Down "
                        + "for about 1.5 seconds to return to HyperOS. No partitions or system files are modified.")
                .setPositiveButton("Switch", (d, w) -> runCtl("switch --confirmed", "Switch"))
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void runCtl(String args, String label) {
        updateStatus(label + " running...");
        executor.execute(() -> {
            String cmd = "sh " + CTL + " " + args + " 2>&1";
            int code = runRoot(cmd);
            main.post(() -> {
                if (code == 0) {
                    updateStatus(label + " finished.");
                } else {
                    updateStatus(label + " failed (exit " + code + "). See logs.");
                }
            });
        });
    }

    private void installScripts() {
        updateStatus("Installing scripts...");
        executor.execute(() -> {
            try {
                File dir = new File(getFilesDir(), "bootstrap/scripts");
                if (!dir.exists() && !dir.mkdirs()) {
                    throw new IllegalStateException("cannot create " + dir);
                }
                String[] names = getAssets().list("scripts");
                if (names == null || names.length == 0) {
                    throw new IllegalStateException("no bundled scripts in APK assets");
                }
                for (String name : names) {
                    if (!name.endsWith(".sh")) {
                        continue;
                    }
                    File out = new File(dir, name);
                    try (InputStream in = getAssets().open("scripts/" + name);
                         OutputStream os = new FileOutputStream(out)) {
                        byte[] buf = new byte[8192];
                        int n;
                        while ((n = in.read(buf)) > 0) {
                            os.write(buf, 0, n);
                        }
                    }
                }
                String src = dir.getAbsolutePath();
                String cmd = "mkdir -p " + STAGE + "/scripts " + STAGE + "/logs "
                        + STAGE + "/config " + STAGE + "/markers && "
                        + "cp " + src + "/*.sh " + STAGE + "/scripts/ && "
                        + "chmod 755 " + STAGE + "/scripts/*.sh && "
                        + "ls -l " + STAGE + "/scripts";
                int code = runRoot(cmd);
                main.post(() -> updateStatus(code == 0
                        ? "Scripts installed to " + STAGE + "/scripts."
                        : "Script install failed (exit " + code + "). See logs."));
            } catch (Exception e) {
                appendLog("installScripts error: " + e + "\n");
                main.post(() -> updateStatus("Script install failed. See logs."));
            }
        });
    }

    private int runRoot(String command) {
        appendLog("\n$ su -c " + command + "\n");
        Process process = null;
        try {
            ProcessBuilder pb = new ProcessBuilder("su", "-c", command);
            pb.redirectErrorStream(true);
            process = pb.start();
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(process.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    appendLog(line + "\n");
                }
            }
            return process.waitFor();
        } catch (Exception e) {
            appendLog("error: " + e + "\n");
            return -1;
        } finally {
            if (process != null) {
                process.destroy();
            }
        }
    }

    private void clearLogs() {
        logBuffer.setLength(0);
        logView.setText("");
    }

    private void appendLog(String text) {
        main.post(() -> {
            logBuffer.append(text);
            logView.setText(logBuffer.toString());
            logView.post(() -> {
                View parent = (View) logView.getParent();
                if (parent instanceof ScrollView) {
                    ((ScrollView) parent).fullScroll(View.FOCUS_DOWN);
                }
            });
        });
    }

    private void updateStatus(String text) {
        statusView.setText(text);
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        executor.shutdownNow();
    }
}
