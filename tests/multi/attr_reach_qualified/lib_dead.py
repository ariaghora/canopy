def live() -> int:
    from pkg.leaf import VAL
    return VAL + 1


def main() -> int:
    # Unreachable: Runner.main() must NOT trigger this dead function.
    import no_such_dead_mod_xyz
    return no_such_dead_mod_xyz.x
