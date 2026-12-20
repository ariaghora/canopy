# Differential test for leaf-function rt_enter/rt_leave elision and
# exact RecursionError preservation on all potentially recursive paths.


def leaf_arith(a: int, b: int) -> int:
    x = a * 3 + b * 2
    if x > 10:
        return x - 5
    return x + 7


def leaf_containers(s: str, k: int) -> tuple[int, str, int]:
    nums = [k, k + 1, k + 2]
    d = {"a": k * 10, "b": k * 20}
    return (len(s) + len(nums) + d["a"] + abs(-k), chr(ord("A") + (k % 26)), nums[1])


class Box:
    def __init__(self, v: int) -> None:
        self.v = v

    def get_scaled(self, m: int) -> int:
        return self.v * m + 1


def direct_rec(n: int) -> int:
    if n == 0:
        return 0
    return 1 + direct_rec(n - 1)


def ping(n: int) -> int:
    return pong(n + 1)


def pong(n: int) -> int:
    return ping(n + 1)


def rec_with_leaf(n: int) -> int:
    v = leaf_arith(n, 1)
    return rec_with_leaf(v)


class RecAdd:
    def __add__(self, other: object) -> object:
        return self + other


def main() -> None:
    print("leaf_arith:", leaf_arith(4, 5), leaf_arith(1, 1))
    print("leaf_containers:", leaf_containers("hello", 3))
    b = Box(9)
    print("box:", b.get_scaled(4))
    print("deep_ok:", direct_rec(100))

    try:
        direct_rec(-1)
        print("direct_rec: NO_ERROR")
    except RecursionError:
        print("direct_rec: RecursionError")

    try:
        ping(0)
        print("mutual_rec: NO_ERROR")
    except RecursionError:
        print("mutual_rec: RecursionError")

    try:
        rec_with_leaf(1)
        print("rec_with_leaf: NO_ERROR")
    except RecursionError:
        print("rec_with_leaf: RecursionError")

    try:
        r = RecAdd()
        _ = r + r
        print("dunder_rec: NO_ERROR")
    except RecursionError:
        print("dunder_rec: RecursionError")


main()
