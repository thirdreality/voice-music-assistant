#!/bin/bash
set -euo pipefail
testdir=$(cd -- "$(dirname -- "$0")" && pwd)
d=$(mktemp -d /tmp/lva-sendspin-null.XXXXXX)
pulse_pid=
test_pid=
stop_pulse() {
    if [[ -n "$pulse_pid" ]]; then
        kill "$pulse_pid" 2>/dev/null || true
        wait "$pulse_pid" 2>/dev/null || true
        pulse_pid=
    fi
}
cleanup() {
    if [[ -n "$test_pid" ]]; then
        kill "$test_pid" 2>/dev/null || true
        wait "$test_pid" 2>/dev/null || true
    fi
    stop_pulse
    rm -rf -- "$d"
}
trap cleanup EXIT
start_pulse() {
    rm -f "$d/native"
    DBUS_SESSION_BUS_ADDRESS="unix:path=$d/unused-bus" PULSE_RUNTIME_PATH="$d" \
        pulseaudio -n --daemonize=no --use-pid-file=no --exit-idle-time=-1 \
        -L 'module-null-sink sink_name=sendspinqa' \
        -L "module-native-protocol-unix socket=$d/native auth-anonymous=1" >>"$d/pulse.log" 2>&1 &
    pulse_pid=$!
    for _ in {1..100}; do
        if [[ -S "$d/native" ]]; then return; fi
        sleep .05
    done
    cat "$d/pulse.log"
    return 1
}
wait_for_signal() {
    local deadline=$((SECONDS + $2))
    until [[ -f "$d/$1" ]]; do
        if ! kill -0 "$test_pid" 2>/dev/null || ((SECONDS >= deadline)); then
            echo "Missing signal $1" >&2
            return 1
        fi
        sleep .05
    done
}
python3 "$testdir/run_target_test.py" "$testdir/sendspin_stall.cpp"
start_pulse
python3 "$testdir/run_target_test.py" "$testdir/sendspin_stall.cpp" "unix:$d/native" "$d" &
test_pid=$!
for i in 0 1 2; do
    wait_for_signal "ready$i" 300
    stop_pulse
    touch "$d/offline$i"
    wait_for_signal "retry$i" 10
    start_pulse
    touch "$d/online$i"
done
wait "$test_pid"
test_pid=
