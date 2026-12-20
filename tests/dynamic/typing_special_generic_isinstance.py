# isinstance() / issubclass() against non-type objects whose class defines __instancecheck__ / __subclasscheck__ (e.g. typing.Mapping, typing.Iterable).
import typing

print("mapping:", isinstance({"a": 1}, typing.Mapping), isinstance([1, 2], typing.Mapping))
print("iterable:", isinstance([1, 2], typing.Iterable), isinstance(42, typing.Iterable))
print("sequence:", isinstance((1, 2), typing.Sequence), isinstance({1: 2}, typing.Sequence))
print("tuple:", isinstance({"a": 1}, (int, typing.Mapping)))
print("subclass:", issubclass(dict, typing.Mapping), issubclass(list, typing.Mapping))


class CustomMatcher:
    def __init__(self, target):
        self.target = target

    def __instancecheck__(self, obj):
        return isinstance(obj, self.target)

    def __subclasscheck__(self, cls):
        return issubclass(cls, self.target)


m = CustomMatcher(str)
print("custom:", isinstance("hi", m), isinstance(1, m), issubclass(str, m), issubclass(int, m))
