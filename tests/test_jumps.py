"""Runs the jumps that LeJIT writes, and checks where they go."""

from ctypes import c_bool, c_long

import pytest


@pytest.mark.parametrize("value", [0, 1])
def test_make_code_conditional(lejit_testing, value):
    is_zero = lejit_testing.test_make_code_conditional
    is_zero.restype = c_bool
    # enough distances for the jump to contain every possible byte
    results = {is_zero(c_long(value), distance) for distance in range(100, 400)}
    assert results == {value == 0}
