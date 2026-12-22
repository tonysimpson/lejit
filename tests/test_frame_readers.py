"""Everything that reads frames sees compiled frames as it sees ceval's: each
reader of frames, run on frames of compiled code called from ceval, called
directly from compiled code, and waiting for a call. The script runs with
and without LeJIT, and must print the same."""

import difflib
import subprocess
import sys

import pytest

SCRIPT = """
import inspect
import sys
import threading
import traceback
import warnings
{start}

def chain(frame):
    names = []
    while frame.f_code.co_name != "<module>":
        names.append(frame.f_code.co_name)
        frame = frame.f_back
    return names

def shown(mapping):
    # objects by their type, as their reprs differ with their addresses
    def value_shown(value):
        if isinstance(value, (int, str, list)):
            return repr(value)
        return type(value).__name__
    return sorted((name, value_shown(value)) for name, value in mapping.items())

def look(depth):
    frame = sys._getframe(depth + 1)
    stack = inspect.stack()[depth + 1 :]
    return {
        "f_back chain": chain(frame),
        "f_lineno": frame.f_lineno,
        "f_lasti": frame.f_lasti,
        "f_locals": shown(frame.f_locals),
        "inspect.stack": [(info.function, info.lineno) for info in stack[:-1]],
    }

def callee(a, b):
    total = a + b
    return {
        "callee's frame": look(0),
        "middle's frame, waiting for callee": look(1),
        "locals()": shown(locals()),
        "eval()": eval("a + total"),
        "sys._current_frames() chain": chain(
            sys._current_frames()[threading.get_ident()]
        ),
    }

def middle(x):
    y = x * 2
    words = ["a", x]
    return callee(x, y)

def warns(a):
    warnings.warn("careful", stacklevel=2)
    return a

def middle_warns(x):
    z = x + 1
    return warns(z)

def fails(a):
    b = a + 1
    return 1 // (a - a)

def middle_fails(x):
    w = x * 3
    return fails(w)

class Base:
    def size(self):
        return {"Child.size's frame, after super()": look(1)}

class Child(Base):
    def size(self):
        inner = 7
        return super().size()

def middle_method(x):
    child = Child()
    return child.size()

# not compiled, for its with: so ceval calls the compiled functions
def run():
    seen = {"middle(5)": middle(5), "middle_method(1)": middle_method(1)}
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        middle_warns(2)
    seen["warning's place"] = [(warning.filename, warning.lineno) for warning in caught]
    try:
        middle_fails(4)
    except ZeroDivisionError as error:
        # without run's own frame, whose locals hold all of the above
        entries = list(traceback.walk_tb(error.__traceback__))[1:]
        for frame, line in entries:
            seen[f"traceback {frame.f_code.co_name}"] = [line, shown(frame.f_locals)]
    return seen

# one line for each reading, named by what was read
def printed(readings, path=""):
    for name, value in readings.items():
        if isinstance(value, dict):
            printed(value, path + name + " / ")
        else:
            print(f"{path}{name}: {value}")

for _ in range(3):
    seen = run()
printed(seen)
{end}
"""

COMPILED = [
    "callee",
    "middle",
    "warns",
    "middle_warns",
    "fails",
    "middle_fails",
    "middle_method",
    "Base.size",
    # Child.size isn't compiled yet, so super() is read in a ceval frame
]


def run(with_lejit):
    start = "import lejit" if with_lejit else ""
    end = f"assert all(lejit.is_compiled(f) for f in [{', '.join(COMPILED)}])"
    script = SCRIPT.replace("{start}", start).replace(
        "{end}", end if with_lejit else ""
    )
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.returncode == 0, process.stderr
    return process.stdout


def test_frames_read_as_in_ceval():
    ceval = run(with_lejit=False).splitlines()
    lejit = run(with_lejit=True).splitlines()
    if lejit != ceval:
        differences = difflib.unified_diff(ceval, lejit, "ceval", "lejit", lineterm="")
        pytest.fail("\n".join(differences), pytrace=False)
