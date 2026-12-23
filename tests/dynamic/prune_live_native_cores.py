"""Post-prune live native cores: live references (direct, dynamic dispatch, eval) must stay linked."""

import lzma
import unicodedata


def get_base():
    return object


class LiveWorker(get_base()):
    def use_unicodedata(self, s: str) -> str:
        return unicodedata.name(s)

    def use_lzma(self, b: bytes) -> bytes:
        return lzma.decompress(lzma.compress(b))

    def use_eval(self, expr: str):
        return eval(expr, {"a": 10, "b": 32})


def dispatch(obj: object, suffix: str, arg):
    return getattr(obj, "use_" + suffix)(arg)


w = LiveWorker()
print("uni:", w.use_unicodedata("A"))
print("lzma:", dispatch(w, "lzma", b"canopy-aot").decode("ascii"))
print("eval:", w.use_eval("a + b"))
