import pytest


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_dict(run_compiled):
    def make_dict(a, b):
        return {a: 1, b: 2}

    assert run_compiled(make_dict, "x", "y") == {"x": 1, "y": 2}


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_dict_with_repeated_key(run_compiled):
    def make_dict(a, b):
        return {a: 1, b: 2}

    assert run_compiled(make_dict, "x", "x") == {"x": 2}


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_dict_with_unhashable_key(run_compiled):
    def make_dict(key):
        return {key: 1}

    with pytest.raises(RuntimeError, match="unhashable"):
        run_compiled(make_dict, [])
