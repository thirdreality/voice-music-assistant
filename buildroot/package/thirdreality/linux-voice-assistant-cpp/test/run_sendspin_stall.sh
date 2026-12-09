#!/bin/bash
set -euo pipefail
testdir=$(cd -- "$(dirname -- "$0")" && pwd)
d=$(mktemp -d /tmp/lva-sendspin-null.XXXXXX)
DBUS_SESSION_BUS_ADDRESS="unix:path=$d/unused-bus" PULSE_RUNTIME_PATH="$d" \
    pulseaudio -n --daemonize=no --use-pid-file=no --exit-idle-time=-1 \
    -L 'module-null-sink sink_name=sendspinqa' \
    -L "module-native-protocol-unix socket=$d/native auth-anonymous=1" >"$d/pulse.log" 2>&1 &
pulse_pid=$!
cleanup() {
    kill "$pulse_pid" 2>/dev/null || true
    wait "$pulse_pid" 2>/dev/null || true
    rm -rf -- "$d"
}
trap cleanup EXIT
for _ in {1..50}; do test -S "$d/native" && break; sleep .05; done
test -S "$d/native"
python3 "$testdir/run_target_test.py" "$testdir/sendspin_stall.cpp"
python3 "$testdir/run_target_test.py" "$testdir/sendspin_stall.cpp" "unix:$d/native"
