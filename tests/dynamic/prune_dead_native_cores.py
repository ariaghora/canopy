"""Post-prune dead native-core elimination: dead methods/functions referencing heavy cores."""


def get_base():
    return object


def dead_helper_lzma(data: bytes) -> bytes:
    import lzma
    return lzma.compress(data)


def dead_helper_unicodedata(s: str) -> str:
    import unicodedata
    return unicodedata.normalize("NFC", s)


def dead_helper_eval(expr: str):
    return eval(expr)


class Worker(get_base()):
    def live(self, n: int) -> int:
        return n * 3 + 1

    def dead_unicodedata(self, s: str) -> str:
        import unicodedata
        return unicodedata.name(s[0])

    def dead_eval(self, code: str):
        exec("x = 1")
        return compile(code, "<dead>", "eval")

    def dead_lzma(self, b: bytes) -> bytes:
        import lzma
        return lzma.compress(b)

    def dead_bz2(self, b: bytes) -> bytes:
        import bz2
        return bz2.compress(b)

    def dead_zlib(self, b: bytes) -> bytes:
        import zlib
        return zlib.compress(b)


w = Worker()
print("dead_cores_ok:", w.live(13))
