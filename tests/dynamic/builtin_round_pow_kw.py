# Keyword arguments on round() and pow(), preserving left-to-right evaluation order.

order: list[str] = []


def trace(tag, val):
    order.append(tag)
    return val


print(round(3.14159, ndigits=2))
print(round(number=3.14159))
print(round(ndigits=3, number=2.71828))
print(round(1234, ndigits=-2))
print(round(3.14159, ndigits=None))
print(round(ndigits=trace("nd", 2), number=trace("num", 1.2345)))
print(pow(2, 10))
print(pow(2, exp=5, mod=10))
print(pow(mod=trace("m", 7), exp=trace("e", 3), base=trace("b", 2)))
print(order)
