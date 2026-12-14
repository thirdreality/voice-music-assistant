"""Run with the unmodified HA Core 2026.12.2 components directory as argv[1]."""

from __future__ import annotations

import ast
import asyncio
from dataclasses import dataclass
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock

REJECTED = object()


@dataclass
class Accepted:
    wake_word_audio_ms: int


def pipeline(source):
    """Run the real HA stream slicing and stage transitions without importing HA."""
    # Allow Python 3.12 to parse an unrelated Python 3.14 except clause.
    source = source.replace(
        "except asyncio.CancelledError, TimeoutError:",
        "except (asyncio.CancelledError, TimeoutError):",
    )
    nodes = []
    for node in ast.walk(ast.parse(source)):
        if isinstance(node, ast.AsyncFunctionDef):
            if node.name in ("_skip_audio", "_async_execute"):
                nodes.append(node)
        elif isinstance(node, ast.Assign):
            if any(
                isinstance(t, ast.Name) and t.id == "VERIFIED_COMMAND_PREROLL_MS"
                for t in node.targets
            ):
                nodes.append(node)
    ns = dict(
        MS_PER_CHUNK=10, BYTES_PER_CHUNK=320,
        PipelineStage=SimpleNamespace(STT="stt", WAKE_WORD="wake", INTENT="intent"),
        voice_support=SimpleNamespace(WakeWordAccepted=Accepted),
    )
    exec(compile(ast.Module(nodes, []), "default_pipeline.py", "exec"), ns)
    return ns["_async_execute"]


async def check(execute, prefix, verdict, expected_ms):
    # Keep a marker at the start of the command and split across uneven packets.
    pcm = bytes(1340 * 32) + b"what" + bytes(600 * 32)

    async def stream():
        for start in range(0, len(pcm), 768):
            yield pcm[start:start + 768]

    async def stt(metadata, chunks):
        received = b"".join([chunk async for chunk in chunks])
        assert received == pcm[expected_ms * 32:]

    def accept(phrase, timestamp, result):
        assert result is verdict
        assert timestamp == getattr(verdict, "wake_word_audio_ms", prefix)
        return verdict is not REJECTED

    run = SimpleNamespace(
        async_stream=stream, async_wake_word=AsyncMock(return_value=verdict),
        wake_word_timed_out=False,
    )
    host = SimpleNamespace(
        start_stage="stt", end_stage="stt", audio_settings=SimpleNamespace(needs_processor=False),
    )
    processor = SimpleNamespace(
        host=host,
        cleanup=Mock(),
        _async_start_audio_run=AsyncMock(return_value=run),
        _async_close_audio_run=AsyncMock(), process_volume_only=lambda chunks, ms: chunks,
        _accept_wake_word_audio=accept, speech_to_text=AsyncMock(side_effect=stt),
    )
    request = SimpleNamespace(
        stt_stream=stream(),
        wake_word_audio_ms=prefix,
        wake_word_phrase="Okay Nabu" if prefix is not None else None,
        stt_metadata=object(), intent_input=None,
    )
    await execute(processor, request)
    if verdict is REJECTED:
        processor.speech_to_text.assert_not_awaited()
        processor.cleanup.assert_called_once()
    else:
        processor.speech_to_text.assert_awaited_once()


async def main():
    path = Path(sys.argv[1]) / "assist_pipeline/default_pipeline.py"
    patch = Path(__file__).with_name("wake-command.patch")
    patched = subprocess.check_output(
        ["patch", "--batch", "--fuzz=0", "--output=-", str(path), str(patch)],
        text=True, stderr=subprocess.PIPE,
    )
    await check(pipeline(path.read_text()), 1500, Accepted(1680), 1680)
    execute = pipeline(patched)
    await check(execute, 1500, Accepted(1680), 1340)
    await check(execute, 1500, Accepted(1360), 1340)
    await check(execute, 1500, Accepted(1215), 1210)
    await check(execute, 120, Accepted(100), 0)
    await check(execute, 1500, REJECTED, None)
    await check(execute, 1500, None, 1500)
    await check(execute, None, None, 0)
    print("PASS verified boundaries, short prefix, rejected, unverified and ordinary STT")


if __name__ == "__main__":
    asyncio.run(main())
