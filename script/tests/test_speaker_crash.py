"""Exercise the TRSPK crash collector under BusyBox without touching host mounts or logs."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
INIT = ROOT / "buildroot/board/thirdreality/trspk/rootfs/etc/init.d/S04speaker-crash"
SUPERVISOR = ROOT / "buildroot/package/thirdreality/tr-proj-ha-speaker/script/S99ha-speaker"


class CrashCollector(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.store = self.base / "sys/fs/pstore"
        self.store.mkdir(parents=True)
        self.archive = self.base / "data/speaker-crash"
        self.mounts = self.base / "mounts"
        self.mounts.write_text("root /data ext4 rw 0 0\n")
        self.cmdline = self.base / "cmdline"
        self.cmdline.write_text("reboot_mode=normal\n")
        (self.base / "boot_id").write_text("test-boot\n")
        self.script = self.base / "collector"
        collector = (INIT.read_text().replace("/proc/sys/kernel/random/boot_id", "boot_id")
                     .replace("/proc/mounts", "mounts").replace("/proc/cmdline", "cmdline")
                     .replace("store=/sys/", "store=sys/").replace("archive=/data/", "archive=data/"))
        self.script.write_text("""
mount() { echo "$*" >> calls; test ! -e fail-mount; }
dmesg() { cat ring; }
sync() { echo sync >> writes; }
awk() { /bin/busybox awk "$@"; }
""" + collector)

    def collect(self, *args, check=True):
        return subprocess.run(["/bin/busybox", "sh", self.script, *args], cwd=self.base,
                              check=check, timeout=4, capture_output=True, text=True)

    def test_panic_and_normal_boot(self):
        self.cmdline.write_text("foo=1 reboot_mode=kernel_panic bar=1\n")
        record = self.store / "dmesg-ramoops-0.enc.z"
        record.write_bytes(b"panic\0binary\xff")
        console = self.store / "console-ramoops-0"
        console.write_text("last console")
        (self.store / "pmsg-ramoops-0").write_text("private")
        self.collect("start")
        self.assertIn("-t pstore", (self.base / "calls").read_text())
        self.assertEqual({p.name for p in self.archive.iterdir()},
                         {record.name, console.name, "last-reset.log"})
        reset = (self.archive / "last-reset.log").read_text()
        self.assertIn("kernel_panic pstore_mounted=1", reset)
        self.assertIn(record.name, reset)
        self.assertNotIn("foo=1", reset)
        self.assertEqual((self.archive / record.name).read_bytes(), record.read_bytes())
        self.assertEqual(self.archive.stat().st_mode & 0o777, 0o700)
        self.assertEqual((self.archive / record.name).stat().st_mode & 0o777, 0o600)
        writes = (self.base / "writes").read_text()
        self.mounts.write_text(self.mounts.read_text() + "pstore sys/fs/pstore pstore rw 0 0\n")
        self.cmdline.write_text("reboot_mode=normal\n")
        console.write_text("clean")
        self.collect("start")
        self.assertEqual((self.archive / console.name).read_text(), "last console")
        self.assertEqual((self.base / "writes").read_text(), writes)
        self.assertEqual(len((self.base / "calls").read_text().splitlines()), 1)

    def test_mount_failure_and_missing_data(self):
        (self.store / "dmesg-ramoops-0").write_text("Oops")
        (self.base / "fail-mount").touch()
        self.assertNotEqual(self.collect("start", check=False).returncode, 0)
        (self.base / "fail-mount").unlink()
        self.mounts.write_text("")
        self.assertNotEqual(self.collect("start", check=False).returncode, 0)
        self.assertFalse(self.archive.exists())

    def test_watchdog_without_pstore(self):
        self.cmdline.write_text("reboot_mode=watchdog_reboot\n")
        (self.base / "fail-mount").touch()
        self.assertNotEqual(self.collect("start", check=False).returncode, 0)
        reason = self.archive / "last-reset.log"
        self.assertIn("watchdog_reboot pstore_mounted=0", reason.read_text())
        (self.base / "fail-mount").unlink()
        self.collect("start")
        self.assertIn("watchdog_reboot pstore_mounted=1 records=\n", reason.read_text())

    def test_unexpected_restart_uses_previous_start_time(self):
        # Exercise the real launch function with isolated service paths.
        launch = SUPERVISOR.read_text().split("start_voice_assistant() (", 1)[1]
        launch = "start_voice_assistant() (" + launch.split("stop_voice_assistant() (", 1)[0]
        launch = (launch.replace("/etc/init.d/S04speaker-crash", "./collector")
                  .replace("/etc/init.d/S50avahi-daemon", "true")
                  .replace("/usr/bin/linux-voice-assistant-cpp", "true")
                  .replace("/tmp/ha_voice.lock", "lock")
                  .replace("/proc/uptime", "uptime"))
        self.script.write_text("#!/bin/busybox sh\n" + self.script.read_text())
        self.script.chmod(0o755)
        (self.base / "uptime").write_text("400.15 300.00\n")
        (self.base / "ring").write_text("[ 245.5@0]  lva-wake[7]: unhandled exception: 11 DABT\n")
        shell = """
PIDDIR=. VOICE_PIDFILE=pid DISABLE_VOICE=disabled SPEAKER_READY=uptime NTP_DONE=uptime
wifi_local_ready() { return 0; }
is_running() { return 1; }
jq() { echo test; }
""" + launch + "\nstart_voice_assistant auto\n"
        def start():
            subprocess.run(["/bin/busybox", "sh", "-c", shell], cwd=self.base,
                           capture_output=True, check=True, timeout=5)
        start()
        self.assertFalse(self.archive.exists())
        since = self.base / "pid.since"
        self.assertEqual(since.read_text().strip(), "400.15")
        since.write_text("240.01\n")
        start()
        self.assertIn("lva-wake[7]", (self.archive / "voice-fault.log").read_text())
        self.assertEqual(since.read_text().strip(), "400.15")

    def test_filter_and_time_window(self):
        ring = self.base / "ring"
        ring.write_text("[ 11.3@2]  linux-voice-ass[8]: unhandled exception: 11 old\n"
                        "[ 15.8@0]  other[74]: unhandled exception: 11 unrelated\n")
        self.collect("voice", "12.42")
        self.assertFalse(self.archive.exists())
        for name in ("linux-voice-ass", "lva-capture", "lva-wake", "lva-wake-aec"):
            ring.write_text(f"[ 16.1@2]  {name}[19]: unhandled exception: 11 DABT\n"
                            "[ 16.2@2]  7fb38f8000-7fb3b87000 r-xp 00079000 00:11 2223\n"
                            "[ 16.3@2]  FAR : 00000000ffffff88  U\n"
                            "[ 16.4@2]  x5 : 00000000ffffff80 x4 : 0000000000000000\n"
                            "[ 16.5@2]  x1 : 0000000000000000 x0 : 0000000000000000\n"
                            "[ 16.6@2]  private stack data\n"
                            "[ 17.0@0]  other[42]: unhandled exception: 11 unrelated\n")
            self.collect("voice", "12.42")
            saved = (self.archive / "voice-fault.log").read_text()
            for required in ("test-boot", name + "[19]", "FAR :", "x5 :", "00079000"):
                self.assertIn(required, saved)
            self.assertNotIn("private", saved)
            self.assertNotIn("unrelated", saved)


if __name__ == "__main__":
    unittest.main()
