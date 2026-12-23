"""LeJIT patches CPython's frame readers (src/framepatch.c). Each patched
function still has to give CPython's own answer."""

import ctypes
import inspect
import subprocess
import sys
import threading
import traceback
import types
import typing
from builtins import sentinel
import warnings

import pytest

import lejit

JMP_REL32 = 0xE9

PATCHED = [
    "PyEval_GetFrame",
    "PyThreadState_GetFrame",
    "PyEval_GetGlobals",
    "PyEval_GetBuiltins",
    "PyEval_GetLocals",
    "PyEval_GetFrameGlobals",
    "PyEval_GetFrameBuiltins",
    "PyEval_GetFrameLocals",
    "PyFrame_GetBack",
    "PyFrame_GetLocals",
    "PyFrame_GetVar",
    "PyFrame_GetVarString",
    "PyEval_MergeCompilerFlags",
    "_PyThread_CurrentFrames",
    "_PyCoro_ComputeOrigin",
    "PyTraceBack_Here",
    "PyFrame_GetLineNumber",
    "PyFrame_GetLasti",
]


def c_function(name, restype, *argtypes):
    function = getattr(ctypes.pythonapi, name)
    function.restype = restype
    function.argtypes = argtypes
    return function


def borrowed(name):
    """A function that returns a borrowed reference. ctypes would take a
    py_object result as a new reference, so it returns an address, which
    object_at reads."""
    return c_function(name, ctypes.c_void_p)


def object_at(address):
    return ctypes.cast(address, ctypes.py_object).value


@pytest.mark.parametrize("name", PATCHED)
def test_patched_function_starts_with_a_jump(name):
    address = ctypes.cast(getattr(ctypes.pythonapi, name), ctypes.c_void_p)
    assert ctypes.string_at(address.value, 1)[0] == JMP_REL32


def test_current_frame_and_its_dicts():
    frame = sys._getframe()
    assert object_at(borrowed("PyEval_GetFrame")()) is frame
    assert object_at(borrowed("PyEval_GetGlobals")()) is frame.f_globals
    assert object_at(borrowed("PyEval_GetBuiltins")()) is frame.f_builtins
    assert c_function("PyEval_GetFrameGlobals", ctypes.py_object)() is (frame.f_globals)
    assert c_function("PyEval_GetFrameBuiltins", ctypes.py_object)() is (
        frame.f_builtins
    )


def test_current_frame_locals():
    here = "a local"
    assert object_at(borrowed("PyEval_GetLocals")())["here"] == here
    assert c_function("PyEval_GetFrameLocals", ctypes.py_object)()["here"] == here


def test_a_frame_read_from_c():
    here = "a local"
    frame = sys._getframe()
    get_back = c_function("PyFrame_GetBack", ctypes.py_object, ctypes.py_object)
    get_locals = c_function("PyFrame_GetLocals", ctypes.py_object, ctypes.py_object)
    get_var = c_function(
        "PyFrame_GetVar", ctypes.py_object, ctypes.py_object, ctypes.py_object
    )
    get_var_string = c_function(
        "PyFrame_GetVarString", ctypes.py_object, ctypes.py_object, ctypes.c_char_p
    )
    assert get_back(frame) is frame.f_back
    assert get_locals(frame)["here"] == here
    assert get_var(frame, "here") == here
    assert get_var_string(frame, b"here") == here


def test_warning_from_c_gets_the_line_it_was_raised_on():
    # PyErr_WarnEx finds the line through PyThreadState_GetFrame
    warn = c_function(
        "PyErr_WarnEx",
        ctypes.c_int,
        ctypes.py_object,
        ctypes.c_char_p,
        ctypes.c_ssize_t,
    )
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        line = sys._getframe().f_lineno + 1
        warn(UserWarning, b"from C", 1)
    assert [(w.filename, w.lineno) for w in caught] == [(__file__, line)]


def test_sys_functions_are_replaced_when_lejit_is_imported():
    script = (
        "import sys; cpython = sys._getframe, sys._getframemodulename; "
        "import lejit; "
        "print(sys._getframe is not cpython[0], sys._getframe.__self__ is sys, "
        "sys._getframemodulename is not cpython[1])"
    )
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.stdout == "True True True\n", process.stderr


def test_sys_getframe_gives_cpythons_answers():
    def outer():
        return inner()

    def inner():
        return [sys._getframe(depth).f_code.co_name for depth in range(3)]

    assert sys._getframe().f_code.co_name == "test_sys_getframe_gives_cpythons_answers"
    assert outer() == ["inner", "outer", "test_sys_getframe_gives_cpythons_answers"]
    assert str(inspect.signature(sys._getframe)) == "(depth=0, /)"
    with pytest.raises(ValueError, match="call stack is not deep enough"):
        sys._getframe(10_000)
    with pytest.raises(TypeError):
        sys._getframe("one")
    with pytest.raises(TypeError):
        sys._getframe(depth=0)  # CPython's takes no keywords


def test_compile_takes_the_callers_future_flags():
    script = (
        "from __future__ import annotations\n"
        "import lejit\n"
        "exec(compile('def f(x: undefined): pass', 'here', 'exec'))\n"
        "print(f.__annotations__)\n"
    )
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.stdout == "{'x': 'undefined'}\n", process.stderr


def test_current_frames_has_this_threads_frame():
    assert sys._current_frames()[threading.get_ident()] is sys._getframe()


def test_coroutine_origin():
    async def coroutine():
        pass

    depth = sys.get_coroutine_origin_tracking_depth()
    sys.set_coroutine_origin_tracking_depth(1)
    try:
        line = sys._getframe().f_lineno + 1
        made = coroutine()
    finally:
        sys.set_coroutine_origin_tracking_depth(depth)
    made.close()
    assert made.cr_origin == ((__file__, line, "test_coroutine_origin"),)


def test_traceback_has_a_line_for_each_frame():
    def outer():
        inner()

    def inner():
        raise ValueError

    try:
        outer()
    except ValueError as error:
        names = [entry.name for entry in traceback.extract_tb(error.__traceback__)]
    assert names == ["test_traceback_has_a_line_for_each_frame", "outer", "inner"]


MAKER = """
import sys, typing
def module_name(depth=0):
    return sys._getframemodulename(depth=depth)
def make(kind):
    return kind("T") if kind is not typing.TypeAliasType else kind("T", int)
"""


def test_getframemodulename():
    maker = types.ModuleType("maker")
    exec(MAKER, maker.__dict__)
    assert sys._getframemodulename() == __name__
    assert maker.module_name() == "maker"
    assert maker.module_name(depth=1) == __name__


@pytest.mark.parametrize(
    "kind",
    [
        typing.TypeVar,
        typing.ParamSpec,
        typing.TypeVarTuple,
        typing.TypeAliasType,
        sentinel,
    ],
)
def test_types_take_the_module_of_the_function_making_them(kind):
    maker = types.ModuleType("maker")
    exec(MAKER, maker.__dict__)
    assert maker.make(kind).__module__ == "maker"


class SuperOfOurOwn(super):
    pass


class Base:
    def name(self):
        return "base"


class Child(Base):
    def through_a_call(self):
        call = super  # a plain call, not LOAD_SUPER_ATTR
        return call().name()

    def through_init(self):
        made = super.__new__(super)
        made.__init__()
        return made.name()

    def through_a_subclass(self):
        __class__  # gives this method the cell super() needs
        return SuperOfOurOwn().name()

    def with_arguments(self):
        return super(Child, self).name()


def test_super_finds_its_class_and_self_from_the_frame():
    child = Child()
    assert child.through_a_call() == "base"
    assert child.through_init() == "base"
    assert child.through_a_subclass() == "base"
    assert child.with_arguments() == "base"
    with pytest.raises(RuntimeError, match="no arguments"):
        super()


BUILTINS = ["eval", "exec", "globals", "locals", "vars", "dir"]


def test_builtins_are_replaced_when_lejit_is_imported():
    script = (
        "import builtins; "
        f"cpython = [getattr(builtins, name) for name in {BUILTINS}]; "
        "import lejit; "
        f"print([getattr(builtins, name) is not cpython[i] "
        f"for i, name in enumerate({BUILTINS})], "
        "builtins.locals.__self__ is builtins)"
    )
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.stdout == f"{[True] * len(BUILTINS)} True\n", process.stderr


def test_builtins_give_cpythons_answers():
    here = "a local"
    assert locals()["here"] == here
    assert vars()["here"] == here
    assert "here" in dir()
    assert globals() is sys._getframe().f_globals
    assert eval("here") == here
    namespace = {}
    exec("copied = here", {"here": here}, namespace)
    assert namespace == {"copied": here}
    with pytest.raises(TypeError, match="vars.. argument must have __dict__"):
        vars(1)
    with pytest.raises(
        TypeError, match=r"eval\(\) takes at least 1 positional argument"
    ):
        eval()


def test_frame_attributes_give_cpythons_answers():
    def inner():
        here = "a local"
        return sys._getframe(), sys._getframe().f_lineno

    frame, line = inner()
    assert frame.f_back is sys._getframe()
    assert frame.f_locals["here"] == "a local"
    assert frame.f_lineno == line
    assert frame.f_lasti >= 0
    frame.f_trace = None  # CPython's setter is kept
