# str(bytes_like, errors=...) defaults to utf-8 when no codec name is given, while None raises TypeError.

print(str(b"hello\xffworld", errors="replace"))
print(str(b"hello\xffworld", errors="ignore"))
print(str(bytearray(b"ok\xfe!"), errors="replace"))
try:
    str(b"hello", encoding=None, errors="replace")
except TypeError as e:
    print("TypeError:", type(e).__name__)
try:
    str("already str", errors="replace")
except TypeError as e:
    print("TypeError2:", str(e))
