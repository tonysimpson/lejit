"""Reads globals and builtins, as they change."""

import subprocess
import sys

SCRIPT = """
import lejit

limit = 10

def read_limit():
    return limit

def read_len():
    return len

def read_missing():
    return missing

{test}
"""


def check(test):
    command = [sys.executable, "-c", SCRIPT.format(test=test)]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr


def test_global():
    check("""
assert read_limit() == 10
assert lejit.is_compiled(read_limit)
""")


def test_global_changes():
    check("""
assert read_limit() == 10
limit = 20
assert read_limit() == 20
""")


def test_builtin():
    check("""
assert read_len() is len
assert lejit.is_compiled(read_len)
""")


def test_global_hides_a_builtin():
    check("""
assert read_len() is len
len = 5
assert read_len() == 5
del len
assert read_len() is read_limit.__builtins__["len"]
""")


def test_missing():
    check("""
for _ in range(2):
    try:
        read_missing()
    except NameError as e:
        assert str(e) == "name 'missing' is not defined", e
        assert e.name == "missing"
    else:
        raise SystemExit("no exception")
missing = 1
assert read_missing() == 1
assert lejit.is_compiled(read_missing)
""")


def test_builtins_of_the_function():
    check("""
namespace = {"__builtins__": {"len": 7}}
exec("def read_len():\\n    return len", namespace)
assert namespace["read_len"]() == 7
assert lejit.is_compiled(namespace["read_len"])
""")


def test_lazy_import():
    check("""
lazy import json

def read_json():
    return json

assert read_json().dumps(1) == "1"
assert type(globals()["json"]) is type(lejit)
assert lejit.is_compiled(read_json)
""")


def test_changed_inside_a_loop():
    # the call changes the global the loop reads next
    check("""
def change():
    global limit
    limit = 1

def total(n):
    result = 0
    for i in range(n):
        result += limit
        change()
    return result

assert total(3) == 12
assert lejit.is_compiled(total)
""")


def test_changes_every_time():
    # too many values to compile for each: the name is read as it runs
    check("""
for i in range(50):
    limit = i
    assert read_limit() == i
""")


def test_deleted():
    check("""
assert read_limit() == 10
del limit
try:
    read_limit()
except NameError as e:
    assert str(e) == "name 'limit' is not defined", e
else:
    raise SystemExit("no exception")
limit = 3
assert read_limit() == 3
""")


def test_builtin_changes():
    check("""
import builtins

def read_extra():
    return extra

builtins.extra = 1
assert read_extra() == 1
builtins.extra = 2
assert read_extra() == 2
del builtins.extra
try:
    read_extra()
except NameError:
    pass
else:
    raise SystemExit("no exception")
assert lejit.is_compiled(read_extra)
""")


def test_globals_cleared():
    check("""
import types

module = types.ModuleType("m")
exec("value = 1\\ndef read():\\n    return value", module.__dict__)
assert module.read() == 1
read = module.read
module.__dict__.clear()
try:
    read()
except NameError:
    pass
else:
    raise SystemExit("no exception")
module.__dict__["value"] = 2
assert read() == 2
assert lejit.is_compiled(read)
""")


def test_key_not_a_string():
    # after a key that isn't a str, the names of that dict are found as
    # ceval finds them
    check("""
assert read_limit() == 10
globals()[1] = "one"
limit = 2
assert read_limit() == 2
""")


def test_globals_freed():
    # one code object run in new globals each time, which can reuse the
    # memory of freed ones
    check("""
code = compile("def read():\\n    return value", "<m>", "exec")
for i in range(20):
    namespace = {"value": i}
    exec(code, namespace)
    assert namespace["read"]() == i
    del namespace
""")


def test_compiled_code_goes_with_its_globals():
    # code compiled for globals that are freed isn't used for new globals
    # that reuse their memory: a function made in them hasn't been compiled
    check("""
import types

for i in range(20):
    read = types.FunctionType(read_limit.__code__, {"limit": i})
    assert not lejit.is_compiled(read)
    assert read() == i and lejit.is_compiled(read)
    del read
""")


def test_not_leaked():
    # each read takes a reference and gives it back: only the compiled
    # code's own reference stays
    check("""
import sys

held = object()

def read_held(n):
    for i in range(n):
        x = held

read_held(10)
before = sys.getrefcount(held)
read_held(1000)
assert sys.getrefcount(held) == before, sys.getrefcount(held) - before
assert lejit.is_compiled(read_held)
""")


def test_rebound_while_used():
    # after many values the name is read as it runs: the old value is
    # still used after the call rebinds the name
    check("""
class Box:
    def __init__(self, number):
        self.number = number

def rebind(number):
    global box
    box = Box(number + 1000)

def pair(number):
    return box, rebind(number)

for number in range(30):
    box = Box(number)
    first, _ = pair(number)
    assert first.number == number, (first.number, number)
assert lejit.is_compiled(pair)
""")
