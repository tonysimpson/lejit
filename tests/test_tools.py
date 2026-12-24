"""Debuggers, profilers and coverage tools still see functions that LeJIT has
compiled."""

import subprocess
import sys

START = """
import sys

import lejit

def add(a, b):
    c = a + b
    return c

add(1, 2)
assert lejit.is_compiled(add)
events = []
"""


def run(script):
    command = [sys.executable, "-c", START + script]
    return subprocess.run(
        command, capture_output=True, text=True, check=True, timeout=30
    ).stdout


def test_settrace():
    script = """
def trace(frame, event, arg):
    if frame.f_code is add.__code__:
        events.append(event)
    return trace

sys.settrace(trace)
add(1, 2)
sys.settrace(None)
add(1, 2)
print(*events)
"""
    assert run(script) == "call line line return\n"


def test_setprofile():
    script = """
def profile(frame, event, arg):
    if frame.f_code is add.__code__:
        events.append(event)

sys.setprofile(profile)
add(1, 2)
sys.setprofile(None)
add(1, 2)
print(*events)
"""
    assert run(script) == "call return\n"


def test_monitoring_one_function():
    script = """
tool = sys.monitoring.COVERAGE_ID
PY_START = sys.monitoring.events.PY_START
sys.monitoring.use_tool_id(tool, "test")
sys.monitoring.register_callback(
    tool, PY_START, lambda code, offset: events.append(code.co_name)
)
sys.monitoring.set_local_events(tool, add.__code__, PY_START)
add(1, 2)
sys.monitoring.set_local_events(tool, add.__code__, 0)
add(1, 2)
print(*events)
"""
    assert run(script) == "add\n"


def test_monitoring_one_function_called_from_compiled_code():
    script = """
def caller():
    return add(1, 2)

caller()
assert lejit.is_compiled(caller)
tool = sys.monitoring.COVERAGE_ID
PY_START = sys.monitoring.events.PY_START
sys.monitoring.use_tool_id(tool, "test")
sys.monitoring.register_callback(
    tool, PY_START, lambda code, offset: events.append(code.co_name)
)
sys.monitoring.set_local_events(tool, add.__code__, PY_START)
caller()
sys.monitoring.set_local_events(tool, add.__code__, 0)
caller()
print(*events)
"""
    assert run(script) == "add\n"


def test_tool_on_again_after_compiled_calls():
    script = """
def trace(frame, event, arg):
    if frame.f_code is add.__code__:
        events.append(event)

for on in (True, False, True, False):
    sys.setprofile(trace if on else None)
    add(1, 2)
    add(1, 2)
print(*events)
"""
    assert run(script) == "call return call return call return call return\n"
