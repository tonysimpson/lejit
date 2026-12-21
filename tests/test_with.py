"""with statements: __enter__ and __exit__ called as ceval calls them."""

import subprocess
import sys

START = """
import sys
import lejit

class Recorder:
    def __init__(self, suppress=False):
        self.calls = []
        self.suppress = suppress

    def __enter__(self):
        self.calls.append("enter")
        return "value"

    def __exit__(self, kind, exception, traceback):
        self.calls.append(
            (kind and kind.__name__, exception is not None, traceback is not None)
        )
        return self.suppress

def compiled(function):
    assert lejit.is_compiled(function), function.__name__
"""


def check(script):
    command = [sys.executable, "-c", START + script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr


def test_normal_exit():
    check("""
def use(manager):
    with manager as value:
        seen = value
    return seen

for _ in range(2):
    manager = Recorder()
    assert use(manager) == "value"
compiled(use)
assert manager.calls == ["enter", (None, False, False)], manager.calls
""")


def test_return_inside():
    check("""
def use(manager, a):
    with manager:
        return a + 1

for _ in range(2):
    manager = Recorder()
    assert use(manager, 1) == 2
compiled(use)
assert manager.calls == ["enter", (None, False, False)], manager.calls
""")


def test_exception_not_suppressed():
    check("""
def use(manager, a):
    with manager:
        return 1 / a

for _ in range(2):
    manager = Recorder()
    try:
        use(manager, 0)
    except ZeroDivisionError:
        pass
    else:
        raise SystemExit("no exception")
compiled(use)
assert manager.calls == ["enter", ("ZeroDivisionError", True, True)], manager.calls
""")


def test_exception_suppressed():
    check("""
def use(manager, a):
    with manager:
        return 1 / a
    return "suppressed"

for _ in range(2):
    manager = Recorder(suppress=True)
    assert use(manager, 0) == "suppressed"
compiled(use)
assert sys.exception() is None
""")


def test_error_in_exit():
    check("""
class Failing(Recorder):
    def __exit__(self, kind, exception, traceback):
        raise KeyError("exit")

def use(manager, a):
    with manager:
        return 1 / a

for _ in range(2):
    try:
        use(Failing(), 0)
    except KeyError as error:
        context = error.__context__
compiled(use)
assert type(context) is ZeroDivisionError, context
""")


def test_exit_already_bound():
    # a static __exit__ is bound when looked up: it gets no self
    check("""
log = []

class Static:
    def __enter__(self):
        return self

    @staticmethod
    def __exit__(kind, exception, traceback):
        log.append(kind)
        return True

def use(a):
    with Static():
        return 1 / a
    return "suppressed"

for _ in range(2):
    assert use(0) == "suppressed"
    assert use(1) == 1.0
compiled(use)
assert log == [ZeroDivisionError, None, ZeroDivisionError, None], log
""")


def test_not_a_context_manager():
    check("""
class Async:
    async def __aenter__(self):
        pass

    async def __aexit__(self, *exception):
        pass

def use(manager):
    with manager:
        pass

messages = []
for manager in (5, 5, Async(), Async()):
    try:
        use(manager)
    except TypeError as error:
        messages.append(str(error))
compiled(use)
plain = "object does not support the context manager protocol (missed __exit__ method)"
assert messages[1] == "'int' " + plain, messages
assert messages[3] == (
    "'Async' " + plain + " but it supports the asynchronous context manager "
    "protocol. Did you mean to use 'async with'?"
), messages
""")


def test_lock():
    check("""
import threading

def locked(lock, a):
    with lock:
        held = lock.locked()
    return held, lock.locked()

lock = threading.Lock()
for _ in range(2):
    assert locked(lock, 1) == (True, False)
compiled(locked)
""")


def test_not_leaked():
    check("""
import gc

class Plain:
    def __enter__(self):
        return self

    def __exit__(self, *exception):
        return True

def use(manager, a):
    with manager:
        return 1 / a

manager = Plain()
for _ in range(2):
    use(manager, 0)
gc.collect()
before = sys.getrefcount(manager)
for _ in range(1000):
    use(manager, 0)
    use(manager, 1)
gc.collect()
compiled(use)
assert sys.getrefcount(manager) == before, sys.getrefcount(manager) - before
""")


def test_interrupt_in_enter():
    # an interrupt raised by __enter__ comes inside the with, as in ceval
    check("""
from _testinternalcapi import SelfInterruptingContextManager

def use(manager):
    try:
        with manager:
            inside = manager.within()
    except KeyboardInterrupt:
        return manager.within()
    return "no interrupt"

for _ in range(2):
    assert use(SelfInterruptingContextManager()) is False
compiled(use)
""")
