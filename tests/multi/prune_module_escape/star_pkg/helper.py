"""Helper submodule for star_pkg."""


def exported_fn() -> str:
    return "star_exported_ok"


def unexported_fn() -> str:
    return "star_unexported"
