#!/bin/sh
set -eu
testdir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pkg=$(dirname "$testdir")
# The real TTS worker cleans its /tmp/lva-tts directory during startup.
# Isolate it from any other instance on the host.
exec bwrap --ro-bind / / --dev /dev --proc /proc --tmpfs /tmp \
    --setenv LVA_TEST_MODELS "$pkg/models" \
    sh -ec '
        python3 "$1/synthesize_yes.py"
        espeak --stdout -s 180 yes > /tmp/immediate-yes.wav
        espeak --stdout -v en-us -s 150 no > /tmp/no.wav
        for word in immediate-yes yes no; do
            sox "/tmp/$word.wav" -r 16000 -b 16 -e signed-integer -t raw "/tmp/$word.raw" \
                silence 1 0.001 0.2% reverse silence 1 0.003 0.2% reverse
        done
        exec python3 "$1/run_target_test.py" "$1/local_conversation.cpp"
    ' sh "$testdir"
