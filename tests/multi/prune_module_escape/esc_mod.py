"""Module that re-exports a function from reexp_src and escapes to caller."""

from reexp_src import hidden_reexport, unused_reexport


def esc_direct() -> str:
    return "esc_direct_ok"
