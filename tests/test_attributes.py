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


def test_method_called_without_a_bound_method():
    check("""
import gc
from types import MethodType

class Bound:
    def any_bound_method(self):
        return any(type(o) is MethodType for o in gc.get_objects())

def call(bound):
    return bound.any_bound_method()

for _ in range(2):
    found = call(Bound())
assert lejit.is_compiled(call)
assert not found
""")


def test_methods_of_every_kind(run_compiled):
    class Kinds:
        def plain(self, n):
            return ("plain", n)

        @classmethod
        def of_class(cls, n):
            return (cls.__name__, n)

        @staticmethod
        def static(n):
            return ("static", n)

    def on_instance(n):
        return ("instance", n)

    def call_all():
        kinds = Kinds()
        kinds.on_instance = on_instance
        return [
            kinds.plain(1),
            kinds.of_class(2),
            kinds.static(3),
            kinds.on_instance(4),
            "abc".upper(),
        ]

    expected = [("plain", 1), ("Kinds", 2), ("static", 3), ("instance", 4), "ABC"]
    assert run_compiled(call_all, uses=[Kinds, on_instance]) == expected


def test_missing_method(run_compiled):
    class Plain:
        pass

    def call_missing():
        return Plain().missing()

    with pytest.raises(RuntimeError, match="AttributeError.*missing"):
        run_compiled(call_missing, uses=[Plain])


def test_missing_instance_attribute_on_its_own_path():
    # the instance's class has no attribute of that name, so the lookup
    # reports the miss and the compiled code raises AttributeError itself
    check("""
class Point:
    def __init__(self):
        self.x = 1

def read_y(point):
    try:
        return point.y
    except AttributeError as error:
        return str(error), error.name, error.obj is point

for _ in range(2):
    point = Point()
    assert read_y(point) == ("'Point' object has no attribute 'y'", "y", True)
    point.y = 2
    assert read_y(point) == 2
assert lejit.is_compiled(read_y)
""")


def test_missing_attribute_from_a_property_or_getattr():
    # what the class gives decides the error, or a value
    check("""
class Point:
    pass

class Raising(Point):
    @property
    def y(self):
        raise AttributeError("from the property")

class Anything(Point):
    def __getattr__(self, name):
        return "any " + name

def read_y(point):
    try:
        return point.y
    except AttributeError as error:
        return str(error)

for _ in range(2):
    assert read_y(Raising()) == "from the property"
    assert read_y(Anything()) == "any y"
assert lejit.is_compiled(read_y)
Point.__getattr__ = lambda self, name: "late " + name
assert read_y(Point()) == "late y"
""")


def test_missing_attribute_made_when_seen():
    # the AttributeError is made only when something may see it: here a
    # call, sys.exception(), while it is handled
    check("""
import sys

class Point:
    def __init__(self):
        self.x = 1

def read_y(point):
    try:
        return point.y
    except AttributeError:
        return sys.exception()

for _ in range(2):
    point = Point()
    error = read_y(point)
    assert type(error) is AttributeError and error.obj is point
    assert error.name == "y"
    assert str(error) == "'Point' object has no attribute 'y'"
    assert error.__traceback__.tb_lineno - read_y.__code__.co_firstlineno == 2
assert lejit.is_compiled(read_y)
""")


def test_missing_attribute_after_its_class_changes():
    # a load site remembers a class with nothing of the name; any change to
    # the class, or the instance's class, makes it look again
    check("""
class Point:
    def __init__(self):
        self.x = 1

class Child(Point):
    pass

def read_y(point):
    try:
        return point.y
    except AttributeError:
        return "missing"

for _ in range(2):
    assert read_y(Point()) == "missing"
assert lejit.is_compiled(read_y)
Point.y = "class"
assert read_y(Point()) == "class"
Point.y = property(lambda self: "property")
assert read_y(Point()) == "property"
del Point.y
assert read_y(Point()) == "missing"
point = Point()
point.__class__ = Child
Child.y = "child"
assert read_y(point) == "child"
""")
