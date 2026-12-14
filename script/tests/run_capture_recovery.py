"""Cross-compile the production capture path and run it with simulated input under QEMU."""
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import time

root = Path(__file__).resolve().parents[2]
src = root / "buildroot/package/thirdreality/linux-voice-assistant-cpp/src"
afe = root / "buildroot/package/thirdreality/tr-afe"
host = root / "output/3reality_trspk/host"
sysroot = host / "aarch64-buildroot-linux-gnu/sysroot"
sources = ["tools/capture_recovery_test", "audio/AudioCapture", "audio/AfeTestCapture",
           "audio/WebRtcProcessor", "audio/PcmRingBuffer", "audio/WavFile", "util/Log",
           "satellite/LocalStt"]

with tempfile.TemporaryDirectory(prefix="lva-capture-") as tmp:
    tmp = Path(tmp)
    binary = tmp / "capture-test"
    subprocess.run([host / "bin/aarch64-none-linux-gnu-g++", "-std=c++20", "-pthread",
                    "-DWEBRTC_POSIX", "-I", src, "-I", sysroot / "usr/include/webrtc-audio-processing-1",
                    *(src / (name + ".cpp") for name in sources),
                    "-Wl,--wrap=snd_pcm_open,--wrap=snd_pcm_close,--wrap=snd_pcm_readi",
                    "-Wl,--wrap=pa_mainloop_iterate,--wrap=pa_stream_peek,--wrap=pa_stream_drop",
                    "-I", afe / "include", *sorted((afe / "src").glob("*.cpp")),
                    "-lwebrtc-audio-processing-1", "-lpulse", "-lasound",
                    "-o", binary], check=True)
    run = ["qemu-aarch64-static", "-L", sysroot, binary]
    alsa_config = tmp / "alsa.conf"
    alsa_config.write_text("pcm.null { type null }\n")
    subprocess.run(run, env=dict(os.environ, ALSA_CONFIG_PATH=str(alsa_config)), check=True, timeout=110)

    # Run the board's actual monitor loop with a fake service and clock. Other
    # init services are administratively disabled inside this fixture.
    monitor_script = (root / "buildroot/package/thirdreality/tr-proj-ha-speaker/script/S99ha-speaker").read_text()
    monitor = monitor_script.split("monitor_loop() {", 1)[1].split("\n}", 1)[0]
    monitor = monitor.replace("/etc/init.d/S50pulseaudio start", 'echo "$tick" >> "$attempts"')
    attempts = tmp / "attempts"
    shell = """
set -eu
DISABLE_NETMONITOR=/bin/sh
DISABLE_VOICE=/bin/sh
NTP_DONE=/unavailable
CHECK_INTERVAL=10
tick=0
pidof() { [ "$tick" -eq 4 ]; }
sleep() { tick=$((tick + 1)); [ "$tick" -lt 9 ] || exit 0; }
reboot() { exit 27; }
monitor_loop() {
""" + monitor + "\n}\nmonitor_loop\n"
    subprocess.run(["sh", "-c", shell], env=dict(os.environ, attempts=str(attempts)), check=True)
    assert attempts.read_text().splitlines() == ["0", "1", "3", "5", "6", "8"]

    socket = tmp / "native"
    # A desktop PulseAudio daemon can already own org.PulseAudio1 on the
    # host session bus. This fixture only uses its private Unix socket.
    env = dict(os.environ, PULSE_SERVER="unix:" + str(socket), PULSE_RUNTIME_PATH=str(tmp),
               DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(tmp / "unused-bus"))
    def start_server():
        return subprocess.Popen(["pulseaudio", "-n", "--daemonize=no", "--use-pid-file=no",
                                 "--exit-idle-time=-1", "-L", "module-null-sink sink_name=captureqa",
                                 "-L", f"module-native-protocol-unix socket={socket} auth-anonymous=1"],
                                env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    def stop_server(server):
        server.terminate()
        server.wait(timeout=5)

    server = start_server()
    try:
        for _ in range(100):
            if server.poll() is not None:
                raise RuntimeError(f"private PulseAudio exited with status {server.returncode}")
            if socket.exists():
                break
            time.sleep(0.05)
        with subprocess.Popen(run + ["pulse"], env=env, stdout=subprocess.PIPE, text=True) as child:
            # wait(timeout) alone cannot catch a deadlock before stdout closes.
            watchdog = threading.Timer(45, child.kill)
            watchdog.start()
            try:
                for line in child.stdout:
                    if line.strip() == "pulse-ready":
                        stop_server(server)
                    if line.strip() == "pulse-interrupted":
                        server = start_server()
                assert child.wait(timeout=10) == 0, "PulseAudio capture failed or timed out"
            finally:
                watchdog.cancel()
    finally:
        stop_server(server)
    print("Capture recovery: ALSA fragments and xrun, 10 open failures, 10 read failures, 10 timeouts, local STT stall, Pulse reconnect and seven mic privacy boundaries passed")
