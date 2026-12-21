class S(str):
    pass


class B(bytes):
    pass


class BA(bytearray):
    pass


class T(tuple):
    pass


class I(int):
    pass


# str.replace with str subclasses (markupsafe._escape_inner pattern)
raw = """<a href="x">&'test'</a>"""
esc = (
    raw.replace(S("&"), S("&amp;"))
    .replace(S(">"), S("&gt;"))
    .replace(S("<"), S("&lt;"))
    .replace(S("'"), S("&#39;"))
    .replace(S('"'), S("&#34;"))
)
print("escape:", esc)
print("replace_count:", "aaa".replace(S("a"), S("b"), 2))
print("replace_empty:", "ab".replace(S(""), S("-")))

# search / count / index
print("find:", "hello world".find(S("world")), "hello world".rfind(S("l")))
print("index:", "hello world".index(S("lo")), "hello world".rindex(S("o")))
print("count:", "banana".count(S("an")))

# startswith / endswith (direct, tuple, tuple subclass)
print("sw:", "hello".startswith(S("he")), "hello".startswith((S("x"), S("he"))))
print("ew:", "hello".endswith(S("lo")), "hello".endswith(T((S("x"), S("lo")))))

# split / rsplit / partition / rpartition
print("split:", "a::b::c".split(S("::")), "a::b::c".rsplit(S("::"), 1))
print("part:", "a=b=c".partition(S("=")), "a=b=c".rpartition(S("=")))

# strip / lstrip / rstrip
print("strip:", "xxhelloxx".strip(S("x")), "xxhelloxx".lstrip(S("x")), "xxhelloxx".rstrip(S("x")))

# removeprefix / removesuffix
print("rem:", "pre_body_suf".removeprefix(S("pre_")), "pre_body_suf".removesuffix(S("_suf")))

# ljust / rjust / center
print("just:", "hi".ljust(5, S(".")), "hi".rjust(5, S(".")), "hi".center(6, S("*")))

# join
print("join:", ",".join([S("a"), "b", S("c")]), S("-").join([S("x"), S("y")]))

# translate & maketrans
tbl1 = str.maketrans({S("a"): S("X"), S("b"): I(ord("Y"))})
print("tr1:", "abc".translate(tbl1))
tbl2 = str.maketrans(S("ab"), S("12"), S("c"))
print("tr2:", "abccba".translate(tbl2))

# operators: in, +, str.__eq__
print("in:", S("ell") in "hello", S("xyz") in "hello")
print("add:", "hi " + S("there"), S("hi ") + S("there"))
print("eq:", "abc" == S("abc"), S("abc") == "abc")

# encode / decode / fromhex / hex / bytes() / str()
print("enc:", "caf\xe9".encode(S("utf-8"), S("strict")))
print("dec:", b"caf\xc3\xa9".decode(S("utf-8"), S("strict")))
print("fromhex:", bytes.fromhex(S("de ad be ef")))
print("hex:", b"\xde\xad\xbe\xef".hex(S(":")))
print("bytes_ctor:", bytes(S("hi"), S("utf-8"), S("strict")))
print("str_ctor:", str(B(b"hi"), S("utf-8"), S("strict")))

# format with str subclass spec and str subclass value
print("fmt:", format(42, S("05d")), format(S("hi"), S(">5")))

# bytes / bytearray subclasses in bytes methods and operators
print("by_repl:", b"a-b-c".replace(B(b"-"), BA(b":")))
print("by_find:", b"hello".find(B(b"ll")), b"hello".startswith(B(b"he")), b"hello".endswith(BA(b"lo")))
print("by_split:", b"a,b,c".split(B(b",")), b"xxhixx".strip(B(b"x")))
print("by_join:", b"-".join([B(b"a"), BA(b"b"), b"c"]))
print("by_ops:", b"a" + B(b"b"), B(b"b") in b"abc")
