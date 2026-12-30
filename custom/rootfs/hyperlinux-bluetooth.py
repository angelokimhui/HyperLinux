#!/usr/bin/env python3
"""Bring up the Xiaomi 15 (dada) Bluetooth controller inside the HyperLinux chroot.

Android's vendor HAL (android.hardware.bluetooth@aidl-service-qti) owns
/dev/ttyHS0 and /dev/btpower and downloads the Brahma firmware/userspace
init while Bluetooth is enabled in HyperOS. HyperLinux stops that HAL without
powering the controller down (keeping the loaded firmware alive), then attaches
the kernel HCI UART driver in generic H4 mode at the same 8 Mbaud rate and
starts BlueZ on the session's private system bus.

Usage: hyperlinux-bluetooth.py start|stop [LOG_PATH]
"""
import fcntl
import os
import signal
import subprocess
import sys
import time

RUN_DIR = "/run/hyperlinux"
BTATTACH = "/usr/bin/btattach"
BLUETOOTHD = "/usr/libexec/bluetooth/bluetoothd"
BTMGMT = "/usr/bin/btmgmt"
TTY = "/dev/ttyHS0"
BAUD = "8000000"


def log(msg, out=None):
    line = time.strftime("%H:%M:%S ") + msg + "\n"
    if out is not None:
        try:
            out.write(line.encode())
            out.flush()
        except Exception:
            pass
    try:
        sys.stdout.write(line)
        sys.stdout.flush()
    except Exception:
        pass


def read_pid(name):
    try:
        with open(os.path.join(RUN_DIR, name), "r", encoding="ascii") as f:
            return int(f.read().strip())
    except Exception:
        return 0


def write_pid(name, pid):
    try:
        os.makedirs(RUN_DIR, exist_ok=True)
        with open(os.path.join(RUN_DIR, name), "w", encoding="ascii") as f:
            f.write(str(pid) + "\n")
    except Exception:
        pass


def pid_matches(pid, needle):
    if pid <= 0:
        return False
    try:
        with open(f"/proc/{pid}/cmdline", "rb") as f:
            cmd = f.read().replace(b"\0", b" ").decode("utf-8", "replace")
        return needle in cmd
    except Exception:
        return False


def kill_pidfile(name, needle, out, sig):
    pid = read_pid(name)
    if pid > 0 and pid_matches(pid, needle):
        try:
            os.kill(pid, sig)
            log(f"bluetooth: sent signal {sig} to {needle} pid={pid}", out)
            for _ in range(20):
                if not os.path.exists(f"/proc/{pid}"):
                    break
                time.sleep(0.05)
            if os.path.exists(f"/proc/{pid}"):
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        except ProcessLookupError:
            pass
        except Exception as e:
            log(f"bluetooth: signal {needle} failed: {e}", out)
    try:
        os.remove(os.path.join(RUN_DIR, name))
    except FileNotFoundError:
        pass


def stop(out=None, quiet=False):
    kill_pidfile("bluetoothd.pid", "bluetoothd", out, signal.SIGTERM)
    kill_pidfile("btattach.pid", "btattach", out, signal.SIGTERM)
    # Fallback for a stale process whose pidfile was lost.
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        pid = int(entry)
        if pid_matches(pid, "btattach"):
            try:
                os.kill(pid, signal.SIGKILL)
            except Exception:
                pass
    if not quiet:
        log("bluetooth: stopped Linux HCI/BlueZ stack", out)


def wait_for(path, timeout=6.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            return True
        time.sleep(0.1)
    return False


def start(out=None):
    os.makedirs(RUN_DIR, exist_ok=True)
    stop(out, quiet=True)
    if not os.path.exists(TTY):
        log(f"bluetooth: {TTY} missing; cannot attach HCI", out)
        return 1
    # Android's HAL already loaded the Brahma firmware and set the UART to
    # 8 Mbaud while it was running; keep the controller powered and take over
    # the TTY with the generic H4 protocol instead of asking the stock kernel's
    # older btqca driver to download firmware it does not know.
    try:
        p = subprocess.Popen(
            [BTATTACH, "-B", TTY, "-P", "h4", "-S", BAUD],
            stdin=subprocess.DEVNULL,
            stdout=out if out is not None else subprocess.DEVNULL,
            stderr=out if out is not None else subprocess.DEVNULL,
            close_fds=True,
            start_new_session=True,
        )
        write_pid("btattach.pid", p.pid)
        log(f"bluetooth: btattach pid={p.pid} on {TTY} h4 @ {BAUD}", out)
    except Exception as e:
        log(f"bluetooth: btattach launch failed: {e}", out)
        return 1
    if not wait_for("/sys/class/bluetooth/hci0", 6.0):
        log("bluetooth: hci0 did not appear after btattach", out)
        stop(out, quiet=True)
        return 1
    log("bluetooth: hci0 appeared", out)
    # Bring the controller up before bluetoothd starts so BlueZ sees a powered
    # adapter (btmgmt talks directly to the kernel mgmt channel).
    if os.path.exists(BTMGMT):
        try:
            subprocess.run(
                [BTMGMT, "--index", "0", "power", "on"],
                stdin=subprocess.DEVNULL,
                stdout=out if out is not None else subprocess.DEVNULL,
                stderr=out if out is not None else subprocess.DEVNULL,
                timeout=8,
            )
        except Exception as e:
            log(f"bluetooth: btmgmt power on failed: {e}", out)
    try:
        d = subprocess.Popen(
            [BLUETOOTHD, "-n"],
            stdin=subprocess.DEVNULL,
            stdout=out if out is not None else subprocess.DEVNULL,
            stderr=out if out is not None else subprocess.DEVNULL,
            close_fds=True,
            start_new_session=True,
        )
        write_pid("bluetoothd.pid", d.pid)
        time.sleep(0.6)
        log(f"bluetooth: bluetoothd pid={d.pid}", out)
    except Exception as e:
        log(f"bluetooth: bluetoothd launch failed: {e}", out)
    return 0


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ("start", "stop"):
        print("usage: hyperlinux-bluetooth.py start|stop [log]", file=sys.stderr)
        return 2
    log_path = sys.argv[2] if len(sys.argv) > 2 else "/mnt/host/logs/bluetooth.log"
    logf = None
    try:
        os.makedirs(os.path.dirname(log_path), exist_ok=True)
        logf = open(log_path, "ab", buffering=0)
    except Exception:
        logf = None
    try:
        if sys.argv[1] == "start":
            return start(logf)
        stop(logf)
        return 0
    finally:
        if logf is not None:
            try:
                logf.close()
            except Exception:
                pass


if __name__ == "__main__":
    sys.exit(main())
