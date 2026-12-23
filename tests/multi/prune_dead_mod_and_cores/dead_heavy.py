import lzma
import unicodedata


def compress_and_norm(text: str) -> bytes:
    norm = unicodedata.normalize("NFC", text)
    return lzma.compress(norm.encode("utf-8"))


def run_eval(src: str):
    return eval(src)
