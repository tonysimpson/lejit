"""Compiled code runs in its own frame, which tracebacks and callees see."""

import subprocess
import sys

SCRIPT = """
import sys
import lejit

def fail(a, b):
    total = a + b
    items = [a, b]
    half = a / 2.0
    never = 0
    del never
    return missing

def frame_of_failure(a, b):
    try:
        fail(a, b)
    except NameError as e:
        return e.__traceback__.tb_next.tb_frame
    raise SystemExit("no exception")

def caller_name():
    yield sys._getframe(1).f_code.co_name

def first(items):
    for item in items:
        return item

{test}
"""


def check(test):
    command = [sys.executable, "-c", SCRIPT.format(test=test)]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr


def test_locals_in_the_traceback():
    check("""
for _ in range(2):
    frame = frame_of_failure(3, 4)
    assert lejit.is_compiled(fail)
    assert frame.f_locals == {"a": 3, "b": 4, "total": 7, "items": [3, 4], "half": 1.5}, frame.f_locals
""")


def test_line_in_the_traceback():
    check("""
frame = frame_of_failure(3, 4)
frame = frame_of_failure(3, 4)
assert frame.f_lineno == fail.__code__.co_firstlineno + 6, frame.f_lineno
""")


def test_caller_of_the_traceback_frame():
    check("""
frame_of_failure(3, 4)
frame = frame_of_failure(3, 4)
assert frame.f_code is fail.__code__
assert frame.f_back.f_code is frame_of_failure.__code__
""")


def test_frame_seen_by_a_callee():
    check("""
for _ in range(2):
    assert first(caller_name()) == "first"
assert lejit.is_compiled(first)
""")


def test_arguments_not_leaked():
    check("""
argument = object()
before = sys.getrefcount(argument)
for _ in range(100):
    try:
        fail(argument, argument)
    except TypeError:
        pass
assert sys.getrefcount(argument) == before
""")
