import pytest


def test_fstring(run_compiled):
    def greet(name, count):
        return f"hello {name}, {count} times"

    assert run_compiled(greet, "Ann", 3) == "hello Ann, 3 times"


def test_fstring_of_a_str_is_the_str(run_compiled):
    def same(text):
        return f"{text}" is text

    assert run_compiled(same, "a" * 50) is True


def test_format_spec(run_compiled):
    def show(value, width):
        return f"[{value:>6.2f}] [{value:{width}}] [{value:x>{width}}]"

    assert run_compiled(show, 3.14159, 6) == "[  3.14] [3.14159] [3.14159]"


def test_conversions(run_compiled):
    def convert(text):
        return f"{text!s} {text!r} {text!a}"

    assert run_compiled(convert, "é") == "é 'é' '\\xe9'"


def test_many_pieces(run_compiled):
    # more pieces than there are registers
    def join(a, b):
        return f"{a}-{b}-{a + b}-{a * b}-{a - b}-{b - a}-{a}{b}-end"

    assert run_compiled(join, 2, 5) == "2-5-7-10--3-3-25-end"


def test_format_method(run_compiled):
    class Money:
        def __format__(self, spec):
            return "£" + spec

    def show():
        return f"{Money():12}"

    assert run_compiled(show, uses=[Money]) == "£12"


def test_bad_format_spec(run_compiled):
    def show(value):
        return f"{value:q}"

    with pytest.raises(RuntimeError, match="Unknown format code 'q'"):
        run_compiled(show, 5)


def test_fstring_in_an_assert(run_compiled):
    # as in _pydatetime: the message is only made when the check fails
    def days_in_month(month):
        assert 1 <= month <= 12, f"month must be in 1..12, not {month}"
        return 30

    assert run_compiled(days_in_month, 4) == 30
    with pytest.raises(RuntimeError, match="month must be in 1..12, not 13"):
        run_compiled(days_in_month, 13)
