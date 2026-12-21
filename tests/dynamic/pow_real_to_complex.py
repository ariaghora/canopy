# Real-to-complex ** and pow() promotion (CPython 3.15 parity)
def root(a: float, b: float) -> object:
    return pow(a, b)


print("neg_cbrt:", (-8) ** (1 / 3), type((-8) ** (1 / 3)).__name__)
print("neg_sqrt:", (-8.0) ** 0.5, type((-8.0) ** 0.5).__name__)
print("pow_cbrt:", pow(-8, 1 / 3), pow(-8, 1 / 3, None))
print("root_fn:", root(-8.0, 1 / 3))

zs = [None]
print("pow_none_val:", pow(-8, 1 / 3, zs[0]))

x: float = 4.0
print("pos_sqrt:", x ** 0.5, type(x ** 0.5).__name__)
x **= 0.5
print("aug_sqrt:", x, type(x).__name__)

a: float = 2.0
b: float = 3.0
n: int = 3
print("var_pow:", a ** b, a ** 1.5, a ** --2.0, (-2.0) ** b, a ** (1 + 1), a ** ((1 + 1)), a ** n)

ni: int = 4
print("int_sqrt:", ni ** 0.5, (-0.0) ** 0.5, (-8.0) ** 2.0, type((-8.0) ** 2.0).__name__)

f: float = 2.0
print("neg_base_fslot:", (-3) ** f)

m = 3
k = -1
m **= k
print("int_aug_neg:", m, type(m).__name__)

xs = [-8, 0.5]
y = xs[0]
y **= xs[1]
print("val_aug:", y, type(y).__name__)
print("val_computed:", (xs[0] - 5) ** (1 / 2))
print("val_frac:", xs[0] ** 0.5, xs[0] ** xs[1], (-8) ** xs[1])

xs2 = [-8, 2]
print("val_int_pair:", xs2[0] ** xs2[1], type(xs2[0] ** xs2[1]).__name__)

xs3 = [-8, 2.5]
print("pow_val:", pow(xs3[0], xs3[1]), pow(xs3[0], xs3[1], None))

d = {"a": -8, "b": 0.5}
print("dict_pow:", d["a"] ** d["b"])

try:
    _ = (-1e300) ** 2.5
except OverflowError as e:
    print("overflow:", type(e).__name__, str(e))
