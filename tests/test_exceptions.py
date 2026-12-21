import subprocess
import sys

import pytest


def test_exception(run_compiled):
    def add(a, b):
        return a + b

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(add, 1, "b")


def test_finally(run_compiled):
    def add(a, b):
        try:
            a = a + b
        finally:
            b = 0
        return a + b

    assert run_compiled(add, 1, 2) == 3


def test_finally_with_exception(run_compiled):
    def add(a, b):
        try:
            a = a + b
        finally:
            b = 0
        return a + b

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(add, 1, "b")


def test_except(run_compiled):
    def add(a, b):
        try:
            return a + b
        except TypeError:
            return None

    assert run_compiled(add, 1, 2) == 3


def test_except_with_exception(run_compiled):
    def add(a, b):
        try:
            return a + b
        except TypeError:
            return None

    assert run_compiled(add, 1, "b") is None


def check(script):
    process = subprocess.run(
        [sys.executable, "-c", "import sys\nimport lejit\n" + script],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert process.returncode == 0, process.stderr


def test_except_other_type(run_compiled):
    def lookup(items, key):
        try:
            return items[key]
        except TypeError:
            return None

    with pytest.raises(RuntimeError, match="KeyError: 'b'"):
        run_compiled(lookup, {"a": 1}, "b")


def test_except_tuple_as(run_compiled):
    def lookup(items, key):
        try:
            return items[key]
        except (KeyError, IndexError) as error:
            found = type(error).__name__
        return found, "error" in locals()

    assert run_compiled(lookup, [1], 5) == ("IndexError", False)


def test_caught_many_times(run_compiled):
    def count_missing(items, keys):
        missing = 0
        for key in keys:
            try:
                items[key]
            except KeyError:
                missing = missing + 1
        return missing

    assert run_compiled(count_missing, {1: 1, 3: 3}, list(range(1000))) == 998


def test_finally_on_return(run_compiled):
    def tidy(log):
        try:
            return len(log)
        finally:
            log.append("tidied")

    assert run_compiled(tidy, []) == 0


def test_nested(run_compiled):
    def nested(a):
        try:
            try:
                return 1 / a
            except ZeroDivisionError:
                raise ValueError("inner")
        except ValueError as error:
            return str(error), type(error.__context__).__name__

    assert run_compiled(nested, 0) == ("inner", "ZeroDivisionError")


def test_bare_raise(run_compiled):
    def again(a):
        try:
            return 1 / a
        except ZeroDivisionError:
            raise

    with pytest.raises(RuntimeError, match="ZeroDivisionError"):
        run_compiled(again, 0)


def test_except_type_not_an_exception(run_compiled):
    def bad(a):
        try:
            return 1 / a
        except 5:
            return None

    with pytest.raises(RuntimeError, match="catching classes that do not"):
        run_compiled(bad, 0)


def test_break_and_continue(run_compiled):
    def first_number(items):
        for item in items:
            try:
                number = int(item)
            except ValueError:
                continue
            finally:
                items = None
            break
        return number, items

    assert run_compiled(first_number, ["a", "b", "3", "4"]) == (3, None)


def test_exception_being_handled():
    check("""
def inside(a):
    try:
        1 / a
    except ZeroDivisionError:
        return type(sys.exception()).__name__, sys.exc_info()[0].__name__

def after(a):
    try:
        1 / a
    except ZeroDivisionError:
        pass
    return sys.exception()

def called_from_handler():
    return type(sys.exception()).__name__

def calls(a):
    try:
        1 / a
    except ZeroDivisionError:
        return called_from_handler()

for _ in range(2):
    assert inside(0) == ("ZeroDivisionError", "ZeroDivisionError")
    assert after(0) is None
    assert calls(0) == "ZeroDivisionError"
assert lejit.is_compiled(inside)
assert lejit.is_compiled(after)
assert lejit.is_compiled(calls)
""")


def test_handled_exception_put_back():
    # an exception caught while another is handled: the other one is
    # handled again afterwards, and neither is kept
    check("""
import weakref

class Tracked(Exception):
    pass

def inner(a):
    try:
        1 / a
    except ZeroDivisionError:
        pass
    return type(sys.exception()).__name__

def outer(a):
    try:
        raise Tracked(a)
    except Tracked as error:
        seen = weakref.ref(error)
        return inner(0), type(sys.exception()).__name__, seen

for _ in range(2):
    names_inside, name_after, seen = outer(0)
    assert names_inside == "Tracked"
    assert name_after == "Tracked"
    assert seen() is None
    assert inner(0) == "NoneType"
assert lejit.is_compiled(inner)
assert lejit.is_compiled(outer)
""")


def test_traceback_through_finally():
    # the traceback shows where the exception was raised, not the finally
    check("""
def divide(a):
    x = 1
    try:
        x = 1 / a
    finally:
        x = 2
    return x

for _ in range(2):
    try:
        divide(0)
    except ZeroDivisionError as error:
        tb = error.__traceback__.tb_next
assert lejit.is_compiled(divide)
assert tb.tb_lineno == divide.__code__.co_firstlineno + 3, tb.tb_lineno
assert tb.tb_next is None
# the frame itself ended in the finally, as in ceval
assert tb.tb_frame.f_lineno == divide.__code__.co_firstlineno + 5
""")


def test_signal_inside_try():
    check("""
import signal

class Stop(Exception):
    pass

def stop(signum, frame):
    raise Stop

signal.signal(signal.SIGALRM, stop)

def run_until_stopped(n):
    try:
        while True:
            sum(range(n))
    except Stop:
        return "stopped"

for _ in range(2):
    signal.setitimer(signal.ITIMER_REAL, 0.05)
    assert run_until_stopped(1000) == "stopped"
assert lejit.is_compiled(run_until_stopped)
""")


def test_line_after_error_in_except():
    # the frame shows the line that raised last, through the handlers that
    # clean up the except clause
    check("""
def in_named_except():
    try:
        1 / 0
    except Exception as error:
        1 / 0
        pass

for _ in range(2):
    try:
        in_named_except()
    except ZeroDivisionError as error:
        frame = error.__traceback__.tb_next.tb_frame
assert lejit.is_compiled(in_named_except)
assert frame.f_lineno == in_named_except.__code__.co_firstlineno + 4
""")


def test_missing_key_caught_by_class():
    # what catches a missing key is decided when compiling: a base class
    # catches it, another class doesn't
    check("""
def lookup(table, key):
    try:
        try:
            return table[key]
        except ValueError:
            return "value"
    except LookupError as error:
        return type(error).__name__, error.args

for _ in range(2):
    assert lookup({}, "x") == ("KeyError", ("x",))
    assert lookup({"x": 1}, "x") == 1
assert lejit.is_compiled(lookup)
""")


def test_missing_key_while_handled():
    # the KeyError being handled is the one raised, with its traceback
    # entry where it was raised
    check("""
def lookup(table, key):
    try:
        return table[key]
    except KeyError:
        error = sys.exception()
        line = error.__traceback__.tb_lineno - lookup.__code__.co_firstlineno
        return error.args, line, error.__traceback__.tb_next

def after(table, key):
    try:
        table[key]
    except KeyError:
        pass
    return sys.exception()

for _ in range(2):
    assert lookup({}, "x") == (("x",), 2, None)
    assert after({}, "x") is None
assert lejit.is_compiled(lookup)
assert lejit.is_compiled(after)
""")


def test_missing_key_reraised():
    # raised again, the KeyError shows the line it was first raised at
    check("""
def lookup(table, key):
    try:
        return table[key]
    except KeyError:
        raise

for _ in range(2):
    try:
        lookup({}, "x")
    except KeyError as error:
        tb = error.__traceback__.tb_next
        assert tb.tb_lineno - lookup.__code__.co_firstlineno == 2
        assert tb.tb_next is None
assert lejit.is_compiled(lookup)
""")


def test_missing_key_seen_by_calls():
    # a call in the handler sees the KeyError as the exception handled,
    # whether it is C or Python; after the handler, the one handled before
    check("""
def handled():
    return sys.exception()

def lookup(table, key):
    try:
        raise ValueError("first")
    except ValueError:
        try:
            table[key]
        except KeyError:
            seen = repr(sys.exception()), repr(handled())
        return seen, repr(sys.exception())

for _ in range(2):
    assert lookup({}, "x") == (("KeyError('x')", "KeyError('x')"), "ValueError('first')")
assert lejit.is_compiled(lookup)
""")


def test_missing_key_seen_after_a_join():
    # a call after paths in the handler meet sees the KeyError
    check("""
def lookup(table, key, flag):
    try:
        table[key]
    except KeyError:
        if flag:
            where = 1
        else:
            where = 2
        return where, repr(sys.exception())

for _ in range(2):
    assert lookup({}, "x", True) == (1, "KeyError('x')")
    assert lookup({}, "x", False) == (2, "KeyError('x')")
assert lejit.is_compiled(lookup)
""")


def test_missing_key_inside_its_handler():
    # a KeyError raised while one is handled has that one as its context,
    # and the first is handled again after the second's handler
    check("""
def lookup(table, first, second):
    try:
        table[first]
    except KeyError:
        try:
            table[second]
        except KeyError as error:
            inner = repr(error), repr(error.__context__), repr(sys.exception())
        return inner, repr(sys.exception())

for _ in range(2):
    assert lookup({}, "a", "b") == (
        ("KeyError('b')", "KeyError('a')", "KeyError('b')"),
        "KeyError('a')",
    )
assert lejit.is_compiled(lookup)
""")


def test_missing_key_returned():
    # caught and returned, the KeyError is made as it was raised
    check("""
def lookup(table, key):
    try:
        raise ValueError("first")
    except ValueError:
        try:
            table[key]
        except KeyError as error:
            return error

for _ in range(2):
    error = lookup({}, "x")
    assert error.args == ("x",)
    assert repr(error.__context__) == "ValueError('first')"
    line = error.__traceback__.tb_lineno - lookup.__code__.co_firstlineno
    assert line == 5, line
    assert sys.exception() is None
assert lejit.is_compiled(lookup)
""")


def test_missing_key_leaves_its_handler():
    # a KeyError that leaves a KeyError's handler has it as its context,
    # and leaves the exception handled as it was
    check("""
def lookup(table):
    try:
        table["a"]
    except KeyError:
        table["b"]

def calls():
    try:
        raise ValueError("first")
    except ValueError:
        try:
            lookup({})
        except KeyError as error:
            caught = error.args, error.__context__.args
        return caught, repr(sys.exception())

for _ in range(2):
    assert calls() == ((("b",), ("a",)), "ValueError('first')")
assert lejit.is_compiled(lookup)
""")


def test_missing_key_counted():
    # int arithmetic in the handler doesn't need the KeyError, and a call
    # after it still sees it
    check("""
def count(table, keys):
    missing = 0
    for key in keys:
        try:
            table[key]
        except KeyError:
            missing += 1
            if missing == 3:
                return missing, repr(sys.exception())
    return missing

for _ in range(2):
    assert count({}, range(10)) == (3, "KeyError(2)")
    assert count({}, range(2)) == 2
assert lejit.is_compiled(count)
""")


def test_message_exception_caught_and_leaving():
    # an exception LeJIT raises with a message, here for a constant index
    # past the end of a tuple it knows: caught, and leaving the function
    check("""
def caught():
    items = (1, 2)
    try:
        return items[5]
    except IndexError as error:
        line = error.__traceback__.tb_lineno - caught.__code__.co_firstlineno
        return error.args, line

def leaves():
    items = (1, 2)
    return items[5]

for _ in range(2):
    assert caught() == (("tuple index out of range",), 3)
    try:
        leaves()
    except IndexError as error:
        assert error.args == ("tuple index out of range",)
        tb = error.__traceback__.tb_next
        assert tb.tb_lineno - leaves.__code__.co_firstlineno == 2
assert lejit.is_compiled(caught)
assert lejit.is_compiled(leaves)
""")
