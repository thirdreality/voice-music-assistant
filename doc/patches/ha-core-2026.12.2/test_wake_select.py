"""Check an unmodified HA components directory and a patched copy of its selector."""

from __future__ import annotations

import ast
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace

NO_WAKE_WORD = "no_wake_word"


def callback(source: str):
    node = next(
        method
        for cls in ast.parse(source).body
        if isinstance(cls, ast.ClassDef) and cls.name == "EsphomeAssistSatelliteWakeWordSelect"
        for method in cls.body
        if isinstance(method, ast.FunctionDef) and method.name == "async_satellite_config_updated"
    )
    namespace = {"NO_WAKE_WORD": NO_WAKE_WORD}
    exec(compile(ast.Module([node], []), "select.py", "exec"), namespace)
    return namespace[node.name]


def apply(update, current, active, slot=0, slots=None):
    words = {"alexa": "Alexa", "okay_nabu": "Okay Nabu"}
    state = SimpleNamespace(
        _attr_current_option=current,
        _wake_word_index=slot,
        _entry_data=SimpleNamespace(assist_satellite_wake_words=dict(slots or {})),
        async_write_ha_state=lambda: None,
    )
    config = SimpleNamespace(
        max_active_wake_words=2,
        available_wake_words=[
            SimpleNamespace(id=key, wake_word=value) for key, value in words.items()
        ],
        active_wake_words=active,
    )
    update(state, config)
    return state._attr_current_option, state._entry_data.assist_satellite_wake_words


def main():
    source = Path(sys.argv[1]) / "esphome/select.py"
    patch = Path(__file__).with_name("wake-select.patch").resolve()
    patched = subprocess.check_output(
        ["patch", "--batch", "--fuzz=0", "--output=-", str(source.resolve()), str(patch)],
        text=True,
        stderr=subprocess.PIPE,
    )
    old = callback(source.read_text())
    new = callback(patched)
    assert apply(old, "Alexa", ["okay_nabu"])[0] == NO_WAKE_WORD
    assert apply(new, "Alexa", ["okay_nabu"]) == ("Okay Nabu", {0: "okay_nabu"})
    assert apply(new, "Alexa", []) == (NO_WAKE_WORD, {})
    assert apply(new, None, ["unknown"]) == (NO_WAKE_WORD, {})
    assert apply(new, NO_WAKE_WORD, ["alexa"]) == ("Alexa", {0: "alexa"})
    assert apply(new, "Alexa", ["okay_nabu", "alexa"])[0] == "Alexa"
    assert apply(new, "Okay Nabu", ["alexa"], slots={1: "alexa"}) == (
        NO_WAKE_WORD, {1: "alexa"}
    )
    assert apply(new, "Alexa", ["alexa"], slot=1) == ("Alexa", {1: "alexa"})
    print("PASS stale selection, empty, unknown, single, dual and second slot")
    if len(sys.argv) > 2:
        current = "Okay Nabu"
        count = 0
        for line in Path(sys.argv[2]).read_text().splitlines():
            if not line.startswith("active "):
                continue
            _, _, model, phrase = line.split(" ", 3)
            assert apply(new, current, [model]) == (phrase, {0: model})
            current = phrase
            count += 1
        assert count == 100
        print(f"PASS {count} device configuration responses")


if __name__ == "__main__":
    main()
