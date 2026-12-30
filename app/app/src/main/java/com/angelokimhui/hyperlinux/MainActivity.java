package com.angelokimhui.hyperlinux;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.method.ScrollingMovementMethod;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * HyperLinux standalone launcher. Installs/updates the stage from this repo's
 * latest GitHub release, runs the bundled takeover/return supervisor with
 * temporary root, and provides a complete uninstall workflow. No external
 * terminal or shell app is required.
 */
public class MainActivity extends Activity {
    private static final int BG = Color.rgb(14, 17, 22);
    private static final int CARD = Color.rgb(24, 29, 38);
    private static final int TEXT = Color.rgb(236, 239, 244);
    private static final int MUTED = Color.rgb(154, 163, 178);
    private static final int ACCENT = Color.rgb(255, 105, 0);

    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final Handler main = new Handler(Looper.getMainLooper());
    private final StringBuilder logBuffer = new StringBuilder();
    private final List<Button> actionButtons = new ArrayList<>();

    private TextView statusView;
    private TextView logView;
    private PayloadManager payloadManager;
    private boolean busy;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        payloadManager = new PayloadManager(this);
        setContentView(buildUi());
        appendLog("HyperLinux standalone app ready.\n"
                + "Repo: " + PayloadManager.REPO + "\n"
                + "Release channel: " + PayloadManager.CHANNEL + "\n"
                + "Stage: " + PayloadManager.STAGE + "\n");
        updateStatus("Ready — Install / Update fetches the latest GitHub release, then Check and Switch to Linux.");
    }

    private View buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(18), dp(24), dp(18), dp(16));
        root.setBackgroundColor(BG);

        TextView title = new TextView(this);
        title.setText("HyperLinux");
        title.setTextColor(TEXT);
        title.setTextSize(30);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView subtitle = new TextView(this);
        subtitle.setText("Debian 13 arm64 · Denial WM · native kernel · standalone APK");
        subtitle.setTextColor(ACCENT);
        subtitle.setTextSize(13);
        subtitle.setPadding(0, dp(2), 0, dp(14));
        root.addView(subtitle);

        statusView = new TextView(this);
        statusView.setTextColor(TEXT);
        statusView.setTextSize(14);
        statusView.setBackgroundColor(CARD);
        statusView.setPadding(dp(12), dp(10), dp(12), dp(10));
        root.addView(statusView, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        root.addView(buttonRow(
                button("Install / Update", v -> confirmInstall()),
                button("Check", v -> runCtl("check", "Check"))));

        root.addView(buttonRow(
                button("Switch to Linux", v -> confirmSwitch()),
                button("Return to HyperOS", v -> runCtl("return", "Return"))));

        root.addView(buttonRow(
                button("Uninstall stage", v -> confirmUninstall()),
                button("Clear logs", v -> clearLogs())));

        TextView logsLabel = new TextView(this);
        logsLabel.setText("LOGS");
        logsLabel.setTextColor(MUTED);
        logsLabel.setTextSize(12);
        logsLabel.setTypeface(Typeface.DEFAULT_BOLD);
        logsLabel.setPadding(0, dp(14), 0, dp(6));
        root.addView(logsLabel);

        logView = new TextView(this);
        logView.setTextColor(TEXT);
        logView.setTextSize(11);
        logView.setTypeface(Typeface.MONOSPACE);
        logView.setBackgroundColor(CARD);
        logView.setPadding(dp(10), dp(10), dp(10), dp(10));
        logView.setMovementMethod(new ScrollingMovementMethod());
        logView.setTextIsSelectable(true);
        ScrollView logScroll = new ScrollView(this);
        logScroll.setFillViewport(true);
        logScroll.addView(logView);
        LinearLayout.LayoutParams logParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
        logParams.topMargin = dp(2);
        root.addView(logScroll, logParams);
        return root;
    }

    private LinearLayout buttonRow(Button left, Button right) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        lp.setMargins(dp(3), dp(7), dp(3), dp(7));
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
        actionButtons.add(b);
        return b;
    }

    private void confirmInstall() {
        new AlertDialog.Builder(this)
                .setTitle("Install / Update from GitHub?")
                .setMessage("Bundled scripts, configs, and helpers from the APK will be installed to "
                        + PayloadManager.STAGE + ".\n\nThe latest release '" + PayloadManager.CHANNEL
                        + "' from github.com/" + PayloadManager.REPO + " is fetched with SHA-256 checks. "
                        + "A fresh install downloads the Debian rootfs; existing installs only update changed "
                        + "helpers/scripts/compositor.\n\nNo system partitions or persistent properties are modified.")
                .setPositiveButton("Install / Update", (d, w) -> doInstall())
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void doInstall() {
        if (busy) {
            return;
        }
        setBusy(true);
        updateStatus("Installing / updating from GitHub...");
        PayloadManager.Progress progress = new PayloadManager.Progress() {
            @Override
            public void status(String text) {
                main.post(() -> updateStatus(text));
            }

            @Override
            public void log(String text) {
                appendLog(text);
            }
        };
        executor.execute(() -> {
            PayloadManager.Result r = payloadManager.installOrUpdate(progress);
            main.post(() -> {
                setBusy(false);
                updateStatus(r.message);
                appendLog("\n" + r.message + "\n");
            });
        });
    }

    private void runCtl(String args, String label) {
        if (busy) {
            return;
        }
        setBusy(true);
        updateStatus(label + " running...");
        executor.execute(() -> {
            if (!RootShell.exists(PayloadManager.CTL)) {
                main.post(() -> {
                    setBusy(false);
                    updateStatus("HyperLinux stage is not installed. Run Install / Update first.");
                });
                return;
            }
            String cmd = "sh " + RootShell.shellQuote(PayloadManager.CTL) + " " + args + " 2>&1";
            int code = RootShell.run(cmd, this::appendLog);
            main.post(() -> {
                setBusy(false);
                updateStatus(code == 0 ? label + " finished." : label + " failed (exit " + code + "). See logs.");
            });
        });
    }

    private void confirmSwitch() {
        new AlertDialog.Builder(this)
                .setTitle("Switch to Linux?")
                .setMessage("HyperOS userspace will pause for this session and Denial starts with the full "
                        + "HyperLinux configuration (demura, audio bridge, Bluetooth, network handover, "
                        + "hang-kick).\n\nHold Volume Up + Volume Down for about 1 second (or use the app's "
                        + "Return button) to return to HyperOS.\n\nNo partitions or system files are modified.")
                .setPositiveButton("Switch", (d, w) -> runCtl("switch --confirmed", "Switch"))
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void confirmUninstall() {
        new AlertDialog.Builder(this)
                .setTitle("Uninstall HyperLinux stage?")
                .setMessage("This returns to HyperOS if a session is active and removes "
                        + PayloadManager.STAGE + " (rootfs, scripts, helpers, Mesa payload and logs), "
                        + "plus the app's payload download cache.\n\nNo HyperOS system partitions, "
                        + "settings or persistent properties are touched. HyperOS remains fully usable.\n\n"
                        + "Afterwards the HyperLinux app itself can be uninstalled normally from Android Settings.")
                .setPositiveButton("Uninstall stage", (d, w) -> doUninstall())
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void doUninstall() {
        if (busy) {
            return;
        }
        setBusy(true);
        updateStatus("Uninstalling HyperLinux stage...");
        PayloadManager.Progress progress = new PayloadManager.Progress() {
            @Override
            public void status(String text) {
                main.post(() -> updateStatus(text));
            }

            @Override
            public void log(String text) {
                appendLog(text);
            }
        };
        executor.execute(() -> {
            PayloadManager.Result r = payloadManager.uninstall(progress);
            main.post(() -> {
                setBusy(false);
                updateStatus(r.message);
                appendLog("\n" + r.message + "\n");
            });
        });
    }

    private void setBusy(boolean value) {
        busy = value;
        for (Button b : actionButtons) {
            b.setEnabled(!value);
        }
    }

    private void clearLogs() {
        logBuffer.setLength(0);
        logView.setText("");
    }

    private void appendLog(String text) {
        main.post(() -> {
            if (logBuffer.length() > 200000) {
                logBuffer.delete(0, logBuffer.length() - 150000);
            }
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
