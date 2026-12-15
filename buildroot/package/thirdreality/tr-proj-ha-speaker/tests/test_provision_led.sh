#!/bin/sh
# Run with busybox sh. Exercise the production functions without hardware.
set -e
base=$(cd "$(dirname "$0")/../.." && pwd)
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
export POLICY_ROOT="$root"
mkdir -p "$root/bin"
cp "$base/tr-proj-ha-speaker/script/network-policy.sh" "$root/policy"
sed -e '/^case "\$1" in/,$d' -e "s|/var/run/thirdreality|$root/run|g" \
    -e "s|/usr/share/thirdreality/script/network-policy.sh|$root/policy|" \
    "$base/bluez5-utils/bluez_tool.sh" > "$root/blue"
sed -e '/^case "\$1" in/,$d' -e "s|/var/run/thirdreality|$root/run|g" \
    "$base/tr-proj-ha-speaker/script/wifi_connect" > "$root/wifi"
. "$root/blue"
. "$root/wifi"

mock() {
    printf '#!/bin/sh\n%s\n' "$2" > "$root/bin/$1"
    chmod +x "$root/bin/$1"
}
export PATH="$root/bin:$PATH"
mock pidof 'test "$1" = btgatt-server'
mock iw 'echo "Connected to 00:11:22:33:44:55"'
mock ip '[ -f "$POLICY_ROOT/ready" ] && echo "2: wlan0 inet 192.0.2.2/24 scope global"'
mock dbus-send 'echo "$*" >> "$POLICY_ROOT/signals"'
mock start-stop-daemon 'test "$1" = -S'
mock hciconfig 'exit 0'
mock hcitool 'exit 0'
mock wpa_cli 'echo ssid=test'
mock sleep '/bin/sleep 0.05'
mock sync 'exit 0'
restart_dhcp_client() { :; }
update_network_info() { :; }
clean_config() { :; }

wait_until() {
    local tries=100
    until "$@"; do
        tries=$((tries - 1))
        [ "$tries" -gt 0 ] || { echo "Timed out waiting for $*"; exit 1; }
        /bin/sleep 0.02
    done
}

# Stale PID and association without DHCP must still produce a prompt.
echo 99999999 > "$LED_PIDFILE"
service_up
wait_until test -s "$root/signals"
touch "$root/ready"
wait_until test ! -f "$LED_PIDFILE"
wait
grep -q ntf_incoming "$root/signals"
# Already connected at startup. No animation should be submitted.
: > "$root/signals"
service_up
wait
test ! -s "$root/signals"
# Explicit change while still on the previous Wi-Fi. Keep the prompt
# until wifi_connect successfully gets an address for the new connection.
service_up change
wait_until test -s "$root/signals"
( wifi_connect_success )
wait_until test ! -f "$LED_PIDFILE"
wait
test ! -f "$CHANGE_PENDING"
echo "PASS provisioning LED, delayed DHCP, connected boot and explicit Wi-Fi change"
