"""Exercise the pinned Core answer lifecycle with a simulated STT provider.

Pass the path to Core 2026.12.1's homeassistant/components directory.
Requires Python 3.12+ and the assist_satellite manifest requirement hassil==3.13.1.
"""

from __future__ import annotations

import ast
import asyncio
from dataclasses import dataclass, field
from enum import Enum, auto
import logging
from pathlib import Path
import sys
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock

from hassil import Intents, recognize
from hassil.expression import Group, ListReference
from hassil.intents import WildcardSlotList

COMPONENTS = Path(sys.argv[1])
_LOGGER = logging.getLogger("ha-question-simulation")
DOMAIN = "assist_satellite"
PREANNOUNCE_URL = ""
SATELLITE_ABORT = "satellite abort"


def core_function(file: str, cls: str | None, name: str):
    """Load the exact function body, independently of HA's installed integrations."""
    path = COMPONENTS / file
    module = ast.parse(path.read_text())
    scope = next(node for node in module.body if isinstance(node, ast.ClassDef)
                 and node.name == cls) if cls else module
    node = next(node for node in scope.body
                if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name == name)
    node.decorator_list = []
    namespace = dict(globals())
    exec(compile(ast.Module([node], []), str(path), "exec"), namespace)
    return namespace[name]


class PipelineEventType(Enum):
    WAKE_WORD_START = auto()
    STT_START = auto()
    STT_END = auto()
    INTENT_START = auto()
    TTS_START = auto()
    RUN_START = auto()
    RUN_END = auto()


class AssistSatelliteState(Enum):
    IDLE = auto()
    RESPONDING = auto()
    LISTENING = auto()
    PROCESSING = auto()


@dataclass
class PipelineEvent:
    type: PipelineEventType
    data: dict | None = None


@dataclass
class AssistSatelliteAnswer:
    id: str | None
    sentence: str
    slots: dict = field(default_factory=dict)


class HomeAssistantError(Exception):
    def __init__(self, **details):
        super().__init__(details["translation_key"])


class PipelineError(Exception):
    pass


ENTITY = "assist_satellite/entity.py"
ESPHOME = "esphome/assist_satellite.py"
RUN = "assist_pipeline/run.py"
_collect_list_references = core_function(ENTITY, None, "_collect_list_references")


class Satellite:
    ask = core_function(ENTITY, "AssistSatelliteEntity", "async_internal_ask_question")
    event = core_function(ENTITY, "AssistSatelliteEntity", "_internal_on_pipeline_event")
    _question_response_to_answer = core_function(ENTITY, "AssistSatelliteEntity", "_question_response_to_answer")
    stop = core_function(ESPHOME, "EsphomeAssistSatellite", "handle_pipeline_stop")
    _abort_pipeline = core_function(ESPHOME, "EsphomeAssistSatellite", "_abort_pipeline")

    def __init__(self):
        self.hass = SimpleNamespace(config=SimpleNamespace(language="en"))
        self._cancel_running_pipeline = AsyncMock()
        self._resolve_announcement_media_id = AsyncMock(return_value="question")
        self._is_announcing = False
        self._run_has_tts = False
        self._set_state = Mock()
        self.on_pipeline_event = Mock()
        self._audio_queue = asyncio.Queue()


class Run:
    execute = core_function(RUN, "PipelineRun", "async_execute")
    end = core_function(RUN, "PipelineRun", "end")


async def exercise(decline):
    satellite = Satellite()
    run = Run()
    run._started = False
    run._ended = False
    run._set_request_identity = Mock()
    run._cleanup_failed_processor = Mock()
    run.capture_audio = Mock()
    run._stop_debug_recording_thread = AsyncMock()
    run._unregister = Mock()
    run.wake_word_verification = None
    run.process_event = satellite.event
    started = asyncio.Event()

    def run_start(**_):
        run._started = True
        started.set()

    async def process(*_):
        if decline:
            await asyncio.Future()
        else:
            satellite.event(PipelineEvent(PipelineEventType.STT_END, {"stt_output": {"text": "yes"}}))

    async def announce(_):
        request = SimpleNamespace(session=SimpleNamespace(conversation_id="session"),
                                  device_id="speaker", satellite_id="satellite")
        task = asyncio.create_task(run.execute(SimpleNamespace(create_processor_request=lambda: request)))
        satellite._pipeline_task = task
        await started.wait()
        if decline:
            await satellite.stop(True)

    run.start = run_start
    run._async_process = process
    satellite.async_start_conversation = announce
    try:
        answer = await asyncio.wait_for(satellite.ask(question="Continue?",
                                        answers=[{"id": "yes-id", "sentences": ["yes"]}]), 2)
        assert not decline and answer == AssistSatelliteAnswer("yes-id", "yes")
    except HomeAssistantError as error:
        assert decline and str(error) == "no_answer"
    assert run._ended and satellite._ask_question_future is None and not satellite._is_announcing


for refused in (True, False):
    asyncio.run(exercise(refused))
print("Core question matching and no-answer completion passed")
