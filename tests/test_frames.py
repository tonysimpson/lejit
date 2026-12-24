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


def test_locals_when_leaving_through_a_handler():
    # the locals the frame had when the exception left it, past a handler
    # that didn't match, and one that changed a local and raised again
    check("""
def not_matched(a):
    b = a + 1
    try:
        c = 1 / a
    except KeyError:
        pass

def raised_again(a):
    b = 1
    try:
        1 / a
    except ZeroDivisionError:
        b = 2
        raise

def frame_of(function):
    try:
        function(0)
    except ZeroDivisionError as e:
        return e.__traceback__.tb_next.tb_frame
    raise SystemExit("no exception")

for _ in range(2):
    assert frame_of(not_matched).f_locals == {"a": 0, "b": 1}
    assert frame_of(raised_again).f_locals == {"a": 0, "b": 2}
assert lejit.is_compiled(not_matched)
assert lejit.is_compiled(raised_again)
""")


def test_locals_seen_while_handling():
    # a call from the handler sees the locals as they are then
    check("""
def locals_of_handler():
    return dict(sys.exception().__traceback__.tb_frame.f_locals)

def handles(a):
    b = 1
    try:
        1 / a
    except ZeroDivisionError:
        b = 2
        return locals_of_handler()

for _ in range(2):
    assert handles(0) == {"a": 0, "b": 2}
assert lejit.is_compiled(handles)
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


def test_locals_seen_by_a_callee():
    check("""
def read_caller():
    return dict(sys._getframe(1).f_locals)

def change_locals(a):
    b = a * 2
    seen = read_caller()
    b = b + 1
    return seen, read_caller()

for _ in range(2):
    first_read, second_read = change_locals(5)
assert lejit.is_compiled(change_locals)
assert first_read == {"a": 5, "b": 10}, first_read
assert second_read == {"a": 5, "b": 11, "seen": first_read}, second_read
""")


def test_locals_and_eval():
    check("""
def use_eval(a):
    b = a + 1
    return eval("a + b"), locals()

for _ in range(2):
    total, names = use_eval(3)
assert lejit.is_compiled(use_eval)
assert total == 7, total
assert names == {"a": 3, "b": 4}, names
""")


def test_replaced_argument_stays_alive():
    check("""
freed = []

class Noted:
    def __del__(self):
        freed.append(1)

def keep_argument(a):
    # the old a is only on the stack during the call to len
    return a, (a := 0), len(freed)

for _ in range(2):
    before = len(freed)
    kept, _, count = keep_argument(Noted())
    assert count == before, "the argument was freed while still in use"
    del kept
assert lejit.is_compiled(keep_argument)
""")


def test_frame_kept_after_return():
    # a frame object outlives its frame, with the locals and line it ended on
    check("""
saved = []

def save_caller():
    saved.append(sys._getframe(1))

def keep_and_call(a):
    save_caller()
    b = a + 1
    if b:
        pass

for _ in range(2):
    keep_and_call(1)
assert lejit.is_compiled(keep_and_call)
frame = saved[-1]
assert frame.f_locals == {"a": 1, "b": 2}, frame.f_locals
assert frame.f_lineno - frame.f_code.co_firstlineno == 4, frame.f_lineno
""")


def test_frame_in_its_own_locals():
    # as in ceval, the frame and its locals make a cycle for the collector
    check("""
import gc

def make_cycle():
    frame = sys._getframe()

for _ in range(2):
    make_cycle()
assert lejit.is_compiled(make_cycle)
gc.collect()
make_cycle()
assert gc.collect() == 1
""")


# Each local is written for the frame, which makes long code: about 8 KB for
# a call with 800 locals. Many such functions fill the code buffer, so that
# one of those calls starts near its end. The locals are arguments, so the
# functions are short enough to compile.
MANY_LOCALS = """
names = [f"a{i}" for i in range(800)]
source = "def many(save, " + ", ".join(names) + "):\\n    save()\\n"
arguments = [None] * len(names)
functions = []
for _ in range(200):
    exec(source)
    functions.append(many)
"""


def test_many_locals_kept_by_a_frame():
    check(MANY_LOCALS + """
saved = []

def save_caller():
    saved.append(sys._getframe(1))

for many in functions:
    many(save_caller, *arguments)
assert lejit.is_compiled(many)
assert len(saved[-1].f_locals) == 801, len(saved[-1].f_locals)
""")


def test_many_locals_in_a_traceback():
    check(MANY_LOCALS + """
def fail():
    raise ValueError

for many in functions:
    try:
        many(fail, *arguments)
    except ValueError as e:
        frame = e.__traceback__.tb_next.tb_frame
assert lejit.is_compiled(many)
assert len(frame.f_locals) == 801, len(frame.f_locals)
""")
