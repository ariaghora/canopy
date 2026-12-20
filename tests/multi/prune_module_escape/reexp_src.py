"""Source module whose re-exported function is reached only via escaped esc_mod."""


def hidden_reexport() -> str:
    return "hidden_reexport_ok"


def unused_reexport() -> str:
    return "never_called"
