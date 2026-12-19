#!/bin/sh

echo "Setting up ThirdReality environment..."

mkdir -p /data/conf
SOUND_CONF="/data/conf/sound.json"
SETTINGS_CONF="/data/conf/settings.json"
DEVICE_CONF_BAK="/usr/share/thirdreality/conf/device.json"
DEVICE_CONF="/data/conf/device.json"

. /usr/share/thirdreality/script/sound-config.sh
MIC_MUTE=$(boot_microphone_level "$SOUND_CONF" "$DEVICE_CONF" "$SETTINGS_CONF")
VOL=$(jq -r '.volume // 50' "$SOUND_CONF" 2>/dev/null)
VOL=${VOL:-50}

if [ ! -f "$DEVICE_CONF" ] || [ ! -s "$DEVICE_CONF" ] || ! jq empty "$DEVICE_CONF" 2>/dev/null; then
    cp "$DEVICE_CONF_BAK" "$DEVICE_CONF"
fi

CMDLINE_VERSION=$(cat /proc/cmdline | grep -o 'firmware_version=[^ ]*' | cut -d'=' -f2)
FORMATTED_VERSION=$(echo "$CMDLINE_VERSION" | awk -F'.' '{
    printf "%s.%02d.%02d", $1, $2, $3
}')

JSON_VERSION=$(jq -r '.device.firmwareVersion // ""' "$DEVICE_CONF")
if [ "$JSON_VERSION" != "$FORMATTED_VERSION" ]; then
    jq --arg version "$FORMATTED_VERSION" \
        '.device.firmwareVersion = $version' \
        "$DEVICE_CONF" > "${DEVICE_CONF}.tmp" && mv "${DEVICE_CONF}.tmp" "$DEVICE_CONF"
    echo "Version updated to: $FORMATTED_VERSION"
fi

MAC_ADDRESS=$(ifconfig wlan0 | grep "HWaddr" | awk '{print $5}')
while [ -z "$MAC_ADDRESS" ]; do
    sleep 0.5
    MAC_ADDRESS=$(ifconfig wlan0 | grep "HWaddr" | awk '{print $5}')
done
DEVICE_NAME="3RSPK-${MAC_ADDRESS//:/}"

CURRENT_MAC=$(jq -r '.device.macAddress // ""' "$DEVICE_CONF")
CURRENT_NAME=$(jq -r '.device.name // ""' "$DEVICE_CONF")

if [ "$CURRENT_MAC" != "$MAC_ADDRESS" ] || [ "$CURRENT_NAME" != "$DEVICE_NAME" ]; then
    jq --arg mac "$MAC_ADDRESS" --arg name "$DEVICE_NAME" \
        '.device.macAddress = $mac | .device.name = $name' \
        "$DEVICE_CONF" > "${DEVICE_CONF}.tmp" && mv "${DEVICE_CONF}.tmp" "$DEVICE_CONF"
    if ! cmp -s "$DEVICE_CONF" "$DEVICE_CONF_BAK"; then
        cp "$DEVICE_CONF" "$DEVICE_CONF_BAK"
    fi
fi

# head -c 38400 /dev/zero | aplay -D softvol -t raw -f S32_LE -c2 -r48000 > /dev/null 2>&1
# Only a loopback linked to the PDM device uses the mixer setting.
# Older device trees reset the gain to zero on every capture open.
# Index 12 shifts the PDM coefficient by one bit. Compensate the
# measured 2x amplitude in floating point (20 * log10(2) dB).
PDM_GAIN_INDEX=12
PDM_CONFIG=/run/tr-pdm.json
rm -f "$PDM_CONFIG"
if ! amixer cset name='PDM Gain' "$PDM_GAIN_INDEX" > /dev/null 2>&1; then
    echo "Warning: failed to set the PDM capture reference level"
elif [ -e /proc/device-tree/soc/audiobus@0xff642000/loopback@0/mic-src ]; then
    printf '%s\n' '{"capture_gain_db":6.0206}' > "$PDM_CONFIG"
fi
# set volume
if jq -e '.media_muted == true' "$SOUND_CONF" >/dev/null 2>&1; then
    VOL=0
fi
VOLUME_READY=0
for attempt in 1 2 3 4 5 6 7 8 9 10; do
    if /usr/bin/tr-volume set "$VOL" > /dev/null 2>&1; then
        VOLUME_READY=1
        break
    fi
    sleep 0.5
done
if [ "$VOLUME_READY" -ne 1 ]; then
    echo "Warning: failed to apply the persisted speaker volume"
fi
# enable speaker
if [ ! -d "/sys/class/gpio/gpio414" ]; then
    echo 414 > /sys/class/gpio/export
    echo out > /sys/class/gpio/gpio414/direction
    echo 1 > /sys/class/gpio/gpio414/value
fi

# mic_offline(GPIOA_1) to high to unmute the microphone
if [ ! -d "/sys/class/gpio/gpio438" ]; then
    echo 438 > /sys/class/gpio/export
    echo out > /sys/class/gpio/gpio438/direction
    echo "$MIC_MUTE" > /sys/class/gpio/gpio438/value
elif [ "$MIC_MUTE" = 0 ]; then
    echo 0 > /sys/class/gpio/gpio438/value
fi

killall tr_ledring 2>/dev/null || true
sleep 0.2
/usr/share/thirdreality/bin/tr_ledring &
sleep 0.5
dbus-send --system --type=signal /com/3r/EventBus com._3reality.EventBus.LedShow boolean:false array:string:'/usr/share/thirdreality/animation/none.animation'

SPK_NAME=$(jq -r '.device.name // "3RSPK-DEFAULT"' "$DEVICE_CONF")
hostname "$SPK_NAME"

sync
