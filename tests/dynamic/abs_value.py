# abs() on Value operands (int, float, bool, complex, custom __abs__, and TypeError)
class Vec:
    def __init__(self, v: float) -> None:
        self.v = v

    def __abs__(self) -> float:
        return -self.v if self.v < 0.0 else self.v


def f(x):
    return abs(x)


values = [1, -2.5, -4, True, 3 - 4j, Vec(-7.5), "a"]
for v in values[:-1]:
    r = abs(v)
    print(r, type(r).__name__, f(v))

try:
    abs(values[-1])
except TypeError as e:
    print("err:", type(e).__name__, str(e))
