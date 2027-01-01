package com.yajatkumar.androidinstaller;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.InputStreamReader;
import java.io.RandomAccessFile;
import java.util.ArrayList;
import java.util.List;

public class MainActivity extends Activity {

    private static final int INSTALL_RESULT_FAILED = 0;
    private static final int INSTALL_RESULT_SUCCESS = 1;
    private static final int INSTALL_RESULT_UNKNOWN = -1;

    private TextView titleView;
    private TextView infoView;
    private TextView logView;
    private ProgressBar progressBar;
    private Button installButton;
    private ScrollView scrollView;
    private Handler handler;

    private String bootDisk = "";
    private List<String> internalDisks = new ArrayList<>();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        handler = new Handler(Looper.getMainLooper());

        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setPadding(48, 48, 48, 48);
        layout.setBackgroundColor(Color.parseColor("#F5F7FA"));

        titleView = new TextView(this);
        titleView.setText("Install LineageOS to Internal Storage");
        titleView.setTextSize(22);
        titleView.setTextColor(Color.parseColor("#1A202C"));
        titleView.setTypeface(null, Typeface.BOLD);
        layout.addView(titleView);

        infoView = new TextView(this);
        infoView.setTextSize(14);
        infoView.setTextColor(Color.parseColor("#4A5568"));
        infoView.setPadding(0, 16, 0, 24);
        layout.addView(infoView);

        installButton = new Button(this);
        installButton.setText("Start Installation");
        installButton.setBackgroundColor(Color.parseColor("#2B6CB0"));
        installButton.setTextColor(Color.WHITE);
        installButton.setTextSize(16);
        installButton.setTypeface(null, Typeface.BOLD);
        installButton.setPadding(32, 24, 32, 24);
        installButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                confirmInstallation();
            }
        });
        layout.addView(installButton);

        progressBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setIndeterminate(false);
        progressBar.setMax(100);
        progressBar.setProgress(0);
        progressBar.setVisibility(View.GONE);
        progressBar.setPadding(0, 24, 0, 24);
        layout.addView(progressBar);

        scrollView = new ScrollView(this);
        LinearLayout.LayoutParams scrollParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.MATCH_PARENT);
        scrollParams.setMargins(0, 32, 0, 0);
        scrollView.setLayoutParams(scrollParams);
        scrollView.setBackgroundColor(Color.parseColor("#1A202C"));
        scrollView.setPadding(24, 24, 24, 24);

        logView = new TextView(this);
        logView.setTextSize(12);
        logView.setTextColor(Color.parseColor("#E2E8F0"));
        logView.setTypeface(Typeface.MONOSPACE);
        scrollView.addView(logView);

        layout.addView(scrollView);
        setContentView(layout);

        scanDrives();
    }

    private void appendLog(final String text) {
        handler.post(new Runnable() {
            @Override
            public void run() {
                logView.append(text + "\n");
                scrollView.post(new Runnable() {
                    @Override
                    public void run() {
                        scrollView.fullScroll(View.FOCUS_DOWN);
                    }
                });
            }
        });
    }

    private void scanDrives() {
        appendLog("[*] Scanning system storage devices...");
        bootDisk = "";
        internalDisks.clear();

        // 1. Detect boot disk from /proc/mounts (/metadata or /data partition)
        try (BufferedReader br = new BufferedReader(new FileReader("/proc/mounts"))) {
            String line;
            while ((line = br.readLine()) != null) {
                String[] parts = line.split("\\s+");
                if (parts.length >= 2 && (parts[1].equals("/metadata") || parts[1].equals("/data"))) {
                    String dev = parts[0];
                    if (dev.startsWith("/dev/block/")) {
                        String devBase;
                        try {
                            // Resolve /dev/block/by-name/... symlinks to the
                            // actual block node before deriving the parent disk.
                            devBase = new File(dev).getCanonicalFile().getName();
                        } catch (Exception e) {
                            appendLog("[-] Could not resolve boot source " + dev + ": " + e.getMessage());
                            continue;
                        }

                        String candidateDisk = "";
                        if (devBase.matches("mmcblk[0-9]+p[0-9]+")) {
                            candidateDisk = devBase.replaceFirst("p[0-9]+$", "");
                        } else if (devBase.matches("nvme[0-9]+n[0-9]+p[0-9]+")) {
                            candidateDisk = devBase.replaceFirst("p[0-9]+$", "");
                        } else if (devBase.matches("sd[a-z]+[0-9]+")) {
                            candidateDisk = devBase.replaceFirst("[0-9]+$", "");
                        } else if (devBase.matches("mmcblk[0-9]+|nvme[0-9]+n[0-9]+|sd[a-z]+")) {
                            candidateDisk = devBase;
                        } else {
                            appendLog("[-] Boot source is not a recognized physical disk: " + devBase);
                            continue;
                        }

                        bootDisk = candidateDisk;
                        appendLog("[+] Boot source identified: /dev/block/" + bootDisk);
                        break;
                    }
                }
            }
        } catch (Exception e) {
            appendLog("[-] Note: Could not read /proc/mounts: " + e.getMessage());
        }

        // Never guess the boot disk. If /proc/mounts did not expose a
        // recognizable physical source, target selection cannot be made safely.
        if (bootDisk.isEmpty()) {
            titleView.setText("Unable to Identify Boot Storage");
            infoView.setText("The current boot source could not be identified from /proc/mounts.\n"
                    + "Installation is disabled to prevent erasing the wrong disk.\n"
                    + "Check the live USB mount layout and installer logs.");
            installButton.setEnabled(false);
            installButton.setText("Boot Storage Unknown - Install Disabled");
            appendLog("[-] ERROR: Could not identify the boot disk. Refusing to offer an install target.");
            return;
        }

        // Check if already booted from internal storage
        boolean isInternalBoot = false;
        if (bootDisk.startsWith("mmcblk") || bootDisk.startsWith("nvme")) {
            File remFile = new File("/sys/class/block/" + bootDisk + "/removable");
            if (remFile.exists()) {
                try (BufferedReader br = new BufferedReader(new FileReader(remFile))) {
                    String val = br.readLine();
                    if (val != null && val.trim().equals("0")) {
                        isInternalBoot = true;
                    }
                } catch (Exception ignored) {}
            } else {
                isInternalBoot = true;
            }
        }

        if (isInternalBoot) {
            titleView.setText("LineageOS Already Installed");
            infoView.setText("Currently running directly from internal storage (/dev/block/" + bootDisk + ").\n"
                    + "Your Chromebook is fully installed and configured!");
            installButton.setVisibility(View.GONE);
            appendLog("[+] Running from internal storage. Installation not required.");
            return;
        }

        // 2. Enumerate potential target internal storage
        for (String cand : new String[]{"mmcblk1", "mmcblk0", "nvme0n1"}) {
            File candDir = new File("/sys/class/block/" + cand);
            if (candDir.exists() && !bootDisk.equals(cand)) {
                internalDisks.add(cand);
            }
        }

        StringBuilder sb = new StringBuilder();
        sb.append("Boot Source (Live USB): /dev/block/").append(bootDisk).append("\n");
        sb.append("Target Internal Storage: ");
        if (internalDisks.isEmpty()) {
            sb.append("None detected!\n");
            installButton.setEnabled(false);
            installButton.setText("No Internal Storage Found");
            appendLog("[-] Warning: No internal eMMC or NVMe storage found.");
        } else {
            for (String d : internalDisks) {
                long sizeGb = getDiskSizeGb(d);
                sb.append("/dev/block/").append(d);
                if (sizeGb > 0) {
                    sb.append(" (~").append(sizeGb).append(" GB)");
                }
                sb.append(" ");
            }
            sb.append("\n");
            appendLog("[+] Detected internal storage target: /dev/block/" + internalDisks.get(0));
        }
        infoView.setText(sb.toString());
        checkExistingInstallerState();
    }

    private void checkExistingInstallerState() {
        String state = getSystemProperty("vendor.installer.state");
        String serviceState = getSystemProperty("init.svc.install_to_emmc");
        boolean serviceActive = "running".equalsIgnoreCase(serviceState)
                || "restarting".equalsIgnoreCase(serviceState)
                || "stopping".equalsIgnoreCase(serviceState);

        boolean terminalState = "success".equalsIgnoreCase(state)
                || "failed".equalsIgnoreCase(state) || "error".equalsIgnoreCase(state);
        if (serviceActive || "starting".equalsIgnoreCase(state)
                || "running".equalsIgnoreCase(state)
                || (terminalState && !"stopped".equalsIgnoreCase(serviceState))) {
            installButton.setEnabled(false);
            installButton.setText("Installer State Requires Attention");
            infoView.append("\n\nAn installation may still be running, or its state is uncertain. "
                    + "Starting another installation is disabled to protect internal storage.");
            appendLog("[-] Existing installer state detected (service=" + serviceState
                    + ", state=" + state + "). Retry is disabled.");
        } else if ("success".equalsIgnoreCase(state)
                && "stopped".equalsIgnoreCase(serviceState)) {
            installButton.setEnabled(false);
            installButton.setText("Installation Complete");
            appendLog("[+] A completed installation was detected.");
            showRebootDialog();
        } else if (!"stopped".equalsIgnoreCase(serviceState)) {
            installButton.setEnabled(false);
            installButton.setText("Installer State Unknown - Retry Disabled");
            infoView.append("\n\nThe installer service is not confirmed stopped. "
                    + "A new installation is blocked until the state is checked.");
            appendLog("[-] Installer service is not confirmed stopped (service="
                    + serviceState + "); retry is disabled.");
        }
    }

    private long getDiskSizeGb(String diskName) {
        try (BufferedReader br = new BufferedReader(new FileReader("/sys/class/block/" + diskName + "/size"))) {
            String line = br.readLine();
            if (line != null) {
                long sectors = Long.parseLong(line.trim());
                return (sectors * 512L) / (1024L * 1024L * 1024L);
            }
        } catch (Exception ignored) {}
        return 0;
    }

    private void confirmInstallation() {
        if (internalDisks.isEmpty()) return;
        final String targetDisk = internalDisks.get(0);
        long targetGb = getDiskSizeGb(targetDisk);
        String sizeStr = targetGb > 0 ? " (~" + targetGb + " GB)" : "";

        new AlertDialog.Builder(this)
                .setTitle("Confirm Disk Erasure")
                .setMessage("Are you sure you want to install LineageOS to /dev/block/" + targetDisk + sizeStr + "?\n\n"
                        + "WARNING: This will PERMANENTLY ERASE all data on internal storage.\n"
                        + "ChromeOS Depthcharge partitions and Android userdata will be created.")
                .setPositiveButton("Erase & Install", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        startInstallation(targetDisk);
                    }
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void startInstallation(final String target) {
        installButton.setEnabled(false);
        progressBar.setVisibility(View.VISIBLE);
        progressBar.setProgress(0);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        appendLog("\n=======================================================");
        appendLog(" [*] Starting LineageOS Installation to /dev/block/" + target);
        appendLog("=======================================================\n");

        new Thread(new Runnable() {
            @Override
            public void run() {
                int result = runInstallerService(target);
                handler.post(new Runnable() {
                    @Override
                    public void run() {
                        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                        progressBar.setVisibility(View.GONE);
                        if (result == INSTALL_RESULT_SUCCESS) {
                            showRebootDialog();
                        } else if (result == INSTALL_RESULT_FAILED) {
                            installButton.setEnabled(true);
                            appendLog("\n[-] Installation failed and the installer service stopped. "
                                    + "A new attempt requires a fresh confirmation.");
                        } else {
                            installButton.setEnabled(false);
                            installButton.setText("Retry Disabled - State Unknown");
                            infoView.append("\n\nInstaller completion could not be verified. "
                                    + "Do not start another installation. Check installer service and logs first.");
                            appendLog("[-] Installer state is unknown. Retry remains disabled.");
                        }
                    }
                });
            }
        }).start();
    }

    private int runInstallerService(String target) {
        try {
            appendLog("[*] Setting target drive: " + target);
            if (!setSystemProperty("vendor.installer.target", target)
                    || !target.equals(getSystemProperty("vendor.installer.target"))) {
                appendLog("[-] ERROR: Could not verify the selected target disk.");
                return INSTALL_RESULT_UNKNOWN;
            }

            // Reset state before the single init property trigger.
            if (!setSystemProperty("vendor.installer.state", "starting")
                    || !"starting".equals(getSystemProperty("vendor.installer.state"))) {
                appendLog("[-] ERROR: Could not establish a fresh installer state.");
                return INSTALL_RESULT_UNKNOWN;
            }
            if (!setSystemProperty("vendor.installer.percent", "0")) {
                appendLog("[-] ERROR: Could not reset installer progress.");
                return INSTALL_RESULT_UNKNOWN;
            }

            // init.trogdor.rc maps this property trigger to start install_to_emmc.
            // Do not also issue ctl.start: one request path avoids duplicate start races.
            appendLog("[*] Launching installer daemon...");
            if (!setSystemProperty("vendor.installer.action", "start")) {
                appendLog("[-] ERROR: Could not send the installer start request.");
                return INSTALL_RESULT_UNKNOWN;
            }

            long lastPos = 0;
            long startTime = System.currentTimeMillis();
            boolean timeoutNoticeShown = false;
            File logFile = new File("/metadata/install.log");

            while (true) {
                Thread.sleep(500);

                if (!logFile.exists() || !logFile.canRead()) {
                    File alt = new File("/data/local/tmp/install.log");
                    if (alt.exists() && alt.canRead()) {
                        logFile = alt;
                    }
                }

                if (logFile.exists() && logFile.canRead()) {
                    try (RandomAccessFile raf = new RandomAccessFile(logFile, "r")) {
                        if (raf.length() > lastPos) {
                            raf.seek(lastPos);
                            String line;
                            while ((line = raf.readLine()) != null) {
                                appendLog(line);
                            }
                            lastPos = raf.getFilePointer();
                        }
                    } catch (Exception ignored) {}
                }

                String state = getSystemProperty("vendor.installer.state");
                String serviceState = getSystemProperty("init.svc.install_to_emmc");
                String percentStr = getSystemProperty("vendor.installer.percent");
                if (!percentStr.isEmpty()) {
                    try {
                        final int p = Integer.parseInt(percentStr);
                        handler.post(new Runnable() {
                            @Override
                            public void run() {
                                progressBar.setProgress(p);
                            }
                        });
                    } catch (Exception ignored) {}
                }

                boolean serviceStopped = "stopped".equalsIgnoreCase(serviceState);
                boolean terminalSuccess = "success".equalsIgnoreCase(state);
                boolean terminalFailure = "failed".equalsIgnoreCase(state)
                        || "error".equalsIgnoreCase(state);

                if (serviceStopped && terminalSuccess) {
                    return INSTALL_RESULT_SUCCESS;
                }
                if (serviceStopped && terminalFailure) {
                    return INSTALL_RESULT_FAILED;
                }

                // A timeout is not proof that the writer stopped. Keep monitoring
                // and keep the UI locked instead of offering a destructive retry.
                if (!timeoutNoticeShown
                        && (System.currentTimeMillis() - startTime) > 900000L) {
                    timeoutNoticeShown = true;
                    appendLog("[-] Installation is taking longer than 15 minutes. "
                            + "Monitoring continues; retry remains disabled.");
                }

                // If init reports stopped without a terminal result, completion is
                // ambiguous. Fail closed rather than allowing another disk erase.
                if (serviceStopped && !terminalSuccess && !terminalFailure
                        && (System.currentTimeMillis() - startTime) > 10000L) {
                    appendLog("[-] Installer service stopped without a final success/failure state.");
                    return INSTALL_RESULT_UNKNOWN;
                }
            }
        } catch (Exception e) {
            appendLog("[-] Installer exception: " + e.getMessage());
            return INSTALL_RESULT_UNKNOWN;
        }
    }

    private boolean setSystemProperty(String key, String value) {
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"setprop", key, value});
            return p.waitFor() == 0;
        } catch (Exception e) {
            appendLog("[-] Warning: Failed to set " + key + ": " + e.getMessage());
            return false;
        }
    }

    private String getSystemProperty(String key) {
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"getprop", key});
            BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream()));
            String val = br.readLine();
            br.close();
            p.waitFor();
            return val != null ? val.trim() : "";
        } catch (Exception e) {
            return "";
        }
    }

    private void showRebootDialog() {
        new AlertDialog.Builder(this)
                .setTitle("Installation Complete!")
                .setMessage("LineageOS has been successfully installed to your internal storage.\n\n"
                        + "Please remove your USB flash drive and tap Reboot Now.")
                .setCancelable(false)
                .setPositiveButton("Reboot Now", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        try {
                            Runtime.getRuntime().exec(new String[]{"svc", "power", "reboot"});
                        } catch (Exception e) {
                            try {
                                Runtime.getRuntime().exec(new String[]{"reboot"});
                            } catch (Exception ignored) {}
                        }
                    }
                })
                .show();
    }
}
