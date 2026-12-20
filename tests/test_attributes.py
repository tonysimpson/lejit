import subprocess
import sys

import pytest


def test_attribute(run_compiled):
    class Plain:
        pass

    def set_and_get():
        obj = Plain()
        obj.x = 4
        return obj.x

    assert run_compiled(set_and_get, uses=[Plain]) == 4


def test_missing_attribute(run_compiled):
    class Plain:
        pass

    def get_missing():
        return Plain().x

    with pytest.raises(RuntimeError, match="AttributeError"):
        run_compiled(get_missing, uses=[Plain])


def test_slots_attribute(run_compiled):
    class Slots:
        __slots__ = ("x",)

    def set_and_get():
        obj = Slots()
        obj.x = 4
        return obj.x

    assert run_compiled(set_and_get, uses=[Slots]) == 4


def test_missing_slots_attribute(run_compiled):
    class Slots:
        __slots__ = ("x",)

    def get_missing():
        return Slots().x

    with pytest.raises(RuntimeError, match="AttributeError"):
        run_compiled(get_missing, uses=[Slots])


def test_method(run_compiled):
    class Counter:
        def __init__(self):
            self.count = 0

        def add(self, n):
            self.count = self.count + n
            return self.count

    def use_counter():
        counter = Counter()
        counter.add(2)
        return counter.add(3)

    assert run_compiled(use_counter, uses=[Counter]) == 5


def test_method_of_a_builtin(run_compiled):
    def collect(n):
        items = []
        for i in range(n):
            items.append(i)
        return items

    assert run_compiled(collect, 3) == [0, 1, 2]


def test_class_attribute_and_property(run_compiled):
    class Shape:
        sides = 4

        @property
        def double(self):
            return self.sides * 2

    def read():
        shape = Shape()
        return shape.sides, shape.double, Shape.sides

    assert run_compiled(read, uses=[Shape]) == (4, 8, 4)


def test_getattr(run_compiled):
    class Anything:
        def __getattr__(self, name):
            return name

    def read():
        return Anything().colour

    assert run_compiled(read, uses=[Anything]) == "colour"


def check(script):
    process = subprocess.run(
        [sys.executable, "-c", "import lejit\n" + script],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert process.returncode == 0, process.stderr


def test_module_attribute():
    check("""
import math

def read_pi():
    return math.pi

assert read_pi() == math.pi
assert lejit.is_compiled(read_pi)
""")


def test_missing_attribute_names_itself():
    check("""
class Plain:
    colour = "red"

def read_colour(obj):
    return obj.colour

assert read_colour(Plain()) == "red"
assert lejit.is_compiled(read_colour)
obj = object()
try:
    read_colour(obj)
except AttributeError as e:
    assert e.name == "colour" and e.obj is obj
else:
    raise SystemExit("no exception")
""")


def test_method_replaced():
    check("""
class Greeter:
    def greet(self):
        return "hello"

def greet(greeter):
    return greeter.greet()

assert greet(Greeter()) == "hello"
assert lejit.is_compiled(greet)
Greeter.greet = lambda self: "goodbye"
assert greet(Greeter()) == "goodbye"
""")
