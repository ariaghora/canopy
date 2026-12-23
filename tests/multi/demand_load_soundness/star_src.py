__all__ = ["STAR_X", "star_fn"]

STAR_X = 100

def star_fn(v: int) -> int:
    return v + STAR_X

def _private_dead():
    import nonexistent_never_called_xyz_999
    return nonexistent_never_called_xyz_999
