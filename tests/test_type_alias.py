def test_type_alias_in_a_function(run_compiled):
    def alias():
        type Pair = tuple[int, int]
        return [Pair.__name__, repr(Pair.__value__)]

    assert run_compiled(alias) == ["Pair", "tuple[int, int]"]
