import pytest


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_attribute(run_compiled):
    class Plain:
        pass

    def set_and_get():
        obj = Plain()
        obj.x = 4
        return obj.x

    assert run_compiled(set_and_get, uses=[Plain]) == 4


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_missing_attribute(run_compiled):
    class Plain:
        pass

    def get_missing():
        return Plain().x

    with pytest.raises(RuntimeError, match="AttributeError"):
        run_compiled(get_missing, uses=[Plain])


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_slots_attribute(run_compiled):
    class Slots:
        __slots__ = ("x",)

    def set_and_get():
        obj = Slots()
        obj.x = 4
        return obj.x

    assert run_compiled(set_and_get, uses=[Slots]) == 4


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_missing_slots_attribute(run_compiled):
    class Slots:
        __slots__ = ("x",)

    def get_missing():
        return Slots().x

    with pytest.raises(RuntimeError, match="AttributeError"):
        run_compiled(get_missing, uses=[Slots])
