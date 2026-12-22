"""LeJIT patches CPython's frame readers (src/framepatch.c). Each patched
function still has to give CPython's own answer."""

import ctypes
import sys
import warnings

import lejit

JMP_REL32 = 0xE9


def first_byte(function):
    address = ctypes.cast(function, ctypes.c_void_p).value
    return ctypes.string_at(address, 1)[0]


def test_patched_functions_start_with_a_jump():
    assert first_byte(ctypes.pythonapi.PyEval_GetFrame) == JMP_REL32
    assert first_byte(ctypes.pythonapi.PyThreadState_GetFrame) == JMP_REL32


def test_current_frame_from_c():
    # a borrowed reference, so compared by address: ctypes would take it
    # as a new one
    get_frame = ctypes.pythonapi.PyEval_GetFrame
    get_frame.restype = ctypes.c_void_p
    assert get_frame() == id(sys._getframe())


def test_warning_from_c_gets_the_line_it_was_raised_on():
    # PyErr_WarnEx finds the line through PyThreadState_GetFrame
    warn = ctypes.pythonapi.PyErr_WarnEx
    warn.argtypes = [ctypes.py_object, ctypes.c_char_p, ctypes.c_ssize_t]
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        line = sys._getframe().f_lineno + 1
        warn(UserWarning, b"from C", 1)
    assert [(w.filename, w.lineno) for w in caught] == [(__file__, line)]
