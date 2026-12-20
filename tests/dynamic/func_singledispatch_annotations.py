# functools.singledispatch plain @f.register on annotated functions (PEP 649 __annotate__).
import functools


@functools.singledispatch
def describe(x):
    return f"default:{x}"


@describe.register
def _(x: str) -> str:
    return f"str:{x}"


@describe.register
def _(x: int) -> str:
    return f"int:{x * 2}"


@describe.register
def _(x: None) -> str:
    return "none"


@describe.register
def _(x: list | tuple) -> str:
    return f"seq:{len(x)}"


print(describe("hello"))
print(describe(21))
print(describe(None))
print(describe([1, 2, 3]))
print(describe((4, 5)))
print(describe(3.5))
