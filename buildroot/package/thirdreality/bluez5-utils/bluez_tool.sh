#!/bin/sh

BT_PIDFILE="/var/run/thirdreality/bluetooth.pid"
LED_PIDFILE="/var/run/thirdreality/btgatt_led.pid"
GATT_PIDFILE="/var/run/thirdreality/btgatt_server.pid"
CHANGE_PENDING="/var/run/thirdreality/btgatt_change_pending"

mkdir -p /var/run/thirdreality/

check_hci0()
{
	local cnt=15
	while [ $cnt -gt 0 ]; do
		hciconfig hci0 2> /dev/null
		if [ $? -eq 1 ];then
			# echo "checking hci0 ......."
			sleep 1
			cnt=$((cnt - 1))
		else
			break
		fi
	done

	if [ $cnt -eq 0 ];then
		echo "hci0 bring up failed!!!"
		exit 0
	fi
}

led_loop() {
    local policy=/usr/share/thirdreality/script/network-policy.sh
    [ ! -r "$policy" ] || . "$policy"
    while pidof btgatt-server > /dev/null; do
        # DHCP may finish after S99 starts BLE. Leave GATT alive for its
        # reply, but let the current finite yellow animation finish.
        # On a button-initiated change the old network may still be ready.
        if [ ! -f "$CHANGE_PENDING" ] && command -v wifi_local_ready >/dev/null && wifi_local_ready; then
            break
        fi
        dbus-send --system --type=signal /com/3r/EventBus \
            com._3reality.EventBus.LedShow boolean:false \
            array:string:'/usr/share/thirdreality/animation/ntf_incoming.animation'

        sleep 3
    done
    rm -f "$LED_PIDFILE"
}

service_down()
{
	start-stop-daemon -K -q -p "$GATT_PIDFILE" 2>/dev/null
    rm -f "$GATT_PIDFILE"

    start-stop-daemon -K -q -p "$LED_PIDFILE" 2>/dev/null
    rm -f "$LED_PIDFILE" "$CHANGE_PENDING"

    hciconfig hci0 down 2>/dev/null
}

service_up()
{
	check_hci0
	hciconfig hci0 up
	hciconfig hci0 piscan
	hciconfig hci0 leadv 3
	hcitool -i hci0 cmd 0x08 0x000A 01
	sleep 1

    if [ "$1" = change ]; then
        touch "$CHANGE_PENDING"
    else
        rm -f "$CHANGE_PENDING"
    fi
    start-stop-daemon -S -q \
        -p "$GATT_PIDFILE" -m -b \
        -x /usr/bin/btgatt-server

    if [ -f "$LED_PIDFILE" ]; then
        local led_pid=$(cat "$LED_PIDFILE" 2>/dev/null)
        if [ -n "$led_pid" ] && kill -0 "$led_pid" 2>/dev/null; then
            return 0
        else
            rm -f "$LED_PIDFILE"
        fi
    fi
    led_loop &
    echo $! > "$LED_PIDFILE"
}

Blue_start()
{
	echo 0 > /sys/class/rfkill/rfkill0/state
	usleep 500000
	echo 1 > /sys/class/rfkill/rfkill0/state

    start-stop-daemon -S -q \
        -p "$BT_PIDFILE" -m -b \
        -x /usr/bin/brcm_patchram_plus -- \
        --enable_hci --no2bytes --tosleep 200000 --baudrate 115200 \
        -patchram /etc/bluetooth/bcm4343a1.hcd /dev/ttyS1
}

Blue_stop()
{
	echo -n "Stopping bluez"
	service_down
    start-stop-daemon -K -q -p "$BT_PIDFILE" 2>/dev/null
    rm -f "$BT_PIDFILE"
	sleep 2
	echo 0 > /sys/class/rfkill/rfkill0/state
}

case "$1" in
	start)
		Blue_start &
		;;
	stop)
		Blue_stop
		;;
	up)
		service_up
		;;
	down)
		service_down &
		;;
	restart)
		service_down
		Blue_stop
		sleep 1
		Blue_start
		service_up change
		paplay /usr/share/thirdreality/audio/change_wifi.wav &
		;;
	*)
		echo "Usage: $0 {start|stop|up|down|restart}"
		exit 1
esac

exit $?

