import math
import operator


class Idx:
    def __init__(self, n):
        self.n = n

    def __index__(self):
        return self.n


class BadIdx:
    def __index__(self):
        return "not_an_int"


class IntSub(int):
    pass


class SubIdx:
    def __index__(self):
        return IntSub(2)


i0 = Idx(0)
i1 = Idx(1)
i2 = Idx(2)
i3 = Idx(3)
in1 = Idx(-1)

# list methods using arg_index / arg_slice_index
xs = [10, 20, 30, 40]
print("pop0:", xs.pop(i0), xs)
print("pop_neg:", xs.pop(in1), xs)
xs.insert(i1, 99)
print("insert:", xs)
print("list_index:", [5, 6, 7, 6].index(6, i2, i3 + 1 if False else Idx(4)))

# str methods using arg_index / arg_slice_index
print("find:", "ababa".find("a", i1, Idx(4)))
print("ljust:", "x".ljust(i3, "."))
print("zfill:", "7".zfill(i3))
print("split:", "a,b,c,d".split(",", i2))
print("replace:", "aaaa".replace("a", "b", i2))
print("expandtabs:", "a\tb".expandtabs(Idx(4)))

# subscripting and slicing
seq = [100, 200, 300, 400]
print("list_get:", seq[i1], seq[in1], seq[SubIdx()])
seq[i1] = 250
print("list_set:", seq)
del seq[i0]
print("list_del:", seq)
print("tuple_get:", ("p", "q", "r")[i2])
print("str_get:", "hello"[i1])
print("range_get:", range(10, 20)[i3])
print("list_slice:", [0, 1, 2, 3, 4, 5][i1:Idx(5):i2])
print("str_slice:", "abcdef"[i1:Idx(5):i2])
print("range_slice:", list(range(10)[i2:Idx(8):i2]))

# range, round, math, operator.index
print("range:", list(range(i1, Idx(5), i2)))
print("round:", round(3.14159, i2), round(1234, Idx(-2)))
print("math:", math.factorial(Idx(5)), math.gcd(Idx(12), Idx(18)), math.isqrt(Idx(17)))
print("op_index:", operator.index(i3), operator.index(SubIdx()))

# non-int __index__ raises TypeError
for label, fn in [
    ("pop_bad", lambda: [1, 2].pop(BadIdx())),
    ("get_bad", lambda: [1, 2][BadIdx()]),
    ("slice_bad", lambda: [1, 2][BadIdx():]),
    ("round_bad", lambda: round(1.5, BadIdx())),
    ("math_bad", lambda: math.factorial(BadIdx())),
]:
    try:
        fn()
        print(label, "no error")
    except TypeError as e:
        print(label, type(e).__name__, str(e))
