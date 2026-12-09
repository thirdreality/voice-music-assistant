#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
src=$root/buildroot/package/thirdreality/linux-voice-assistant-cpp/src
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
json_include=${NLOHMANN_INCLUDE_DIR:-/usr/include}
if [ ! -f "$json_include/nlohmann/json.hpp" ]; then
    for path in "$root"/output/*/build/json-for-modern-cpp-*/single_include; do
        if [ -f "$path/nlohmann/json.hpp" ]; then json_include=$path; break; fi
    done
fi
"${CXX:-c++}" -std=c++17 -pthread -I"$src" -I"$json_include" \
    "$root/script/tests/mic_config_test.cpp" "$src/state/Preferences.cpp" \
    "$src/state/PreferencesWriter.cpp" "$src/state/ServerState.cpp" \
    "$src/tr/SoundConfWatcher.cpp" "$src/tr/MicMuteGpio.cpp" \
    "$src/tr/NetworkPolicy.cpp" "$src/util/Log.cpp" -lcurl -o "$tmp/test"
"$tmp/test" "$tmp"

. "$root/buildroot/package/thirdreality/tr-proj-ha-speaker/script/sound-config.sh"
sound="$tmp/boot-sound.json"
level() { boot_microphone_level "$sound" "$tmp/device.json" "$tmp/settings.json"; }
[ "$(level)" = 1 ]
[ "$(jq '.mic_mute' "$sound")" = 1 ]
touch "$tmp/device.json"
rm "$sound"
[ "$(level)" = 0 ]
for input in '' '{' '[]' '{"volume":10}' '{"mic_mute":null}' '{"mic_mute":7}' \
             '{"mic_mute":"1junk"}' '{"mic_mute":false}' '{"mic_mute":"0"}'; do
    printf '%s\n' "$input" > "$sound"
    [ "$(level)" = 0 ]
done
for input in '{"mic_mute":1}' '{"mic_mute":"1"}' '{"mic_mute":true}'; do
    printf '%s\n' "$input" > "$sound"
    [ "$(level)" = 1 ]
done
echo 'PASS: microphone config reload, GPIO initialization and factory/used boot'
