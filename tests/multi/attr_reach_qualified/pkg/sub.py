def use_helper() -> int:
    from pkg.leaf import VAL
    return VAL * 2


def from_reexp() -> int:
    from pkg.leaf import VAL
    return VAL + 10


def test() -> int:
    # Unreachable: Runner.test() must NOT trigger this dead function.
    import no_such_dead_test_mod_xyz
    return no_such_dead_test_mod_xyz.y
