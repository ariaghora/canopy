"""Module implementing PEP 562 __getattr__."""


def __getattr__(name: str) -> str:
    if name.startswith("dynamic_"):
        return f"pep562:{name}"
    raise AttributeError(name)
