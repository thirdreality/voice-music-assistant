# Read a single sound.json object. GPIO 438 is active low for microphone mute.
boot_microphone_level() (
    sound_conf=$1
    device_conf=$2
    settings_conf=$3

    if [ ! -e "$sound_conf" ]; then
        level=0
        if [ ! -e "$device_conf" ] && [ ! -e "$settings_conf" ]; then
            level=1
        fi
        # Persist the first-boot decision before exposing an open microphone.
        tmp=$(mktemp "${sound_conf}.XXXXXX") || { echo 0; return; }
        if ! printf '{"volume":50,"mic_mute":%s}\n' "$level" > "$tmp" ||
           ! chmod 0644 "$tmp" || ! mv "$tmp" "$sound_conf"; then
            rm -f "$tmp"
            echo 0
            return
        fi
    fi

    # A malformed or partial file cannot request unmute. Accept the same
    # numeric, boolean and historical string representations as LVA.
    jq -ers 'length == 1 and (.[0] | type == "object" and
        (.mic_mute == 1 or .mic_mute == true or .mic_mute == "1"))' \
        "$sound_conf" >/dev/null 2>&1 && echo 1 || echo 0
)
