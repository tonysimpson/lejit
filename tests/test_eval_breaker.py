"""Compiled loops stop for signals, other threads and the garbage collector."""

import subprocess
import sys

START = """
import _thread
import ctypes
import gc
import signal
import threading
import time
from functools import partial

import lejit

def loop(stop):
    # runs until something is added to stop
    while not stop:
        pass

loop([1])
assert lejit.is_compiled(loop)
"""


def run(script):
    command = [sys.executable, "-c", START + script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr


def test_signal_handler():
    script = """
stop = []
signal.signal(signal.SIGALRM, lambda signum, frame: stop.append(1))
signal.setitimer(signal.ITIMER_REAL, 0.05)
loop(stop)
"""
    run(script)


def test_keyboard_interrupt():
    script = """
threading.Timer(0.05, _thread.interrupt_main).start()
try:
    loop([])
except KeyboardInterrupt as error:
    traceback = error.__traceback__
    while traceback.tb_next:
        traceback = traceback.tb_next
    assert traceback.tb_frame.f_code is loop.__code__
else:
    assert False
"""
    run(script)


def test_other_threads_run():
    script = """
stop = []
threading.Timer(0.05, stop.append, [1]).start()
loop(stop)
"""
    run(script)


def test_same_code_in_two_threads():
    script = """
first, second = [], []
threads = [threading.Thread(target=loop, args=(stop,)) for stop in (first, second)]
for thread in threads:
    thread.start()
time.sleep(0.05)
first.append(1)
threads[0].join()
assert threads[1].is_alive()
second.append(1)
threads[1].join()
"""
    run(script)


def test_exception_from_another_thread():
    script = """
caught = []

def run_loop():
    try:
        loop([])
    except ZeroDivisionError:
        caught.append(1)

thread = threading.Thread(target=run_loop)
thread.start()
time.sleep(0.05)
set_exception = ctypes.pythonapi.PyThreadState_SetAsyncExc
set_exception(ctypes.c_ulong(thread.ident), ctypes.py_object(ZeroDivisionError))
thread.join()
assert caught
"""
    run(script)


def test_garbage_collector():
    script = """
def make_garbage(n):
    i = 0
    while i < n:
        items = [i]
        items[0] = items
        i = i + 1

make_garbage(3)
assert lejit.is_compiled(make_garbage)
before = gc.get_stats()[0]["collections"]
make_garbage(100000)
assert gc.get_stats()[0]["collections"] > before + 10
"""
    run(script)


def test_signal_waiting_when_a_function_starts():
    script = """
def add(a, b):
    return a + b

add(1, 2)
assert lejit.is_compiled(add)
seen = []
signal.signal(signal.SIGUSR1, lambda signum, frame: seen.append(frame.f_code.co_name))
# raise the signal and call add from C, so Python can't run the handler earlier
raise_signal = partial(ctypes.CDLL(None)["raise"], signal.SIGUSR1)
assert next(map(add, iter(raise_signal, None), [1])) == 1
assert seen == ["add"]
"""
    run(script)


def test_interrupt_a_loop_that_counts():
    script = """
def count():
    i = 0
    while True:
        i = i + 1

threading.Timer(0.05, _thread.interrupt_main).start()
try:
    count()
except KeyboardInterrupt:
    assert lejit.is_compiled(count)
else:
    assert False
"""
    run(script)


def test_signal_handler_runs_after_a_call():
    # sum doesn't look for signals, so the handler waits until it returns
    script = """
events = []
note = events.append
numbers = range(30000000)
signal.signal(signal.SIGALRM, lambda signum, frame: note("handler"))

def long_call():
    sum(numbers)
    note("after the call")

long_call()
assert lejit.is_compiled(long_call)
events.clear()
signal.setitimer(signal.ITIMER_REAL, 0.01)
long_call()
assert events == ["handler", "after the call"], events
"""
    run(script)
