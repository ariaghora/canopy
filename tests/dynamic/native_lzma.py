# Differential test for native `_lzma` (CPython 3.15.3 Modules/_lzmamodule.c).
import _lzma
import gc
from typing import Any, Callable


def check(label: str, fn: Callable[[], Any]) -> None:
    try:
        r = fn()
        print("OK", label, repr(r))
    except Exception as e:
        print("ERR", label, type(e).__name__)


# 1. Constants & exception hierarchy
for cname in [
    "FORMAT_AUTO",
    "FORMAT_XZ",
    "FORMAT_ALONE",
    "FORMAT_RAW",
    "CHECK_NONE",
    "CHECK_CRC32",
    "CHECK_CRC64",
    "CHECK_SHA256",
    "CHECK_ID_MAX",
    "CHECK_UNKNOWN",
    "FILTER_LZMA1",
    "FILTER_LZMA2",
    "FILTER_DELTA",
    "FILTER_X86",
    "FILTER_POWERPC",
    "FILTER_IA64",
    "FILTER_ARM",
    "FILTER_ARMTHUMB",
    "FILTER_SPARC",
    "MF_HC3",
    "MF_HC4",
    "MF_BT2",
    "MF_BT3",
    "MF_BT4",
    "MODE_FAST",
    "MODE_NORMAL",
    "PRESET_DEFAULT",
    "PRESET_EXTREME",
]:
    print("const", cname, getattr(_lzma, cname))

print("LZMAError:", issubclass(_lzma.LZMAError, Exception), _lzma.LZMAError.__module__)
for cid in [_lzma.CHECK_NONE, _lzma.CHECK_CRC32, _lzma.CHECK_CRC64, _lzma.CHECK_SHA256, 99]:
    print("check_supported", cid, _lzma.is_check_supported(cid))

# 2. _encode_filter_properties / _decode_filter_properties (used by zipfile ZIP_LZMA)
for spec in [
    {"id": _lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 2, "dict_size": 1 << 20},
    {"id": _lzma.FILTER_LZMA2, "dict_size": 1 << 20},
    {"id": _lzma.FILTER_DELTA, "dist": 4},
    {"id": _lzma.FILTER_X86},
    {"id": _lzma.FILTER_X86, "start_offset": 16},
]:
    enc = _lzma._encode_filter_properties(spec)
    dec = _lzma._decode_filter_properties(spec["id"], enc)
    print("filter_props", spec["id"], enc, sorted(dec.items()))

# 3. FORMAT_XZ with different checks
payload = b"Canopy _lzma differential test! " * 150 + bytes(range(256))
for chk in [_lzma.CHECK_NONE, _lzma.CHECK_CRC32, _lzma.CHECK_CRC64, _lzma.CHECK_SHA256]:
    c = _lzma.LZMACompressor(format=_lzma.FORMAT_XZ, check=chk, preset=3)
    xz = c.compress(payload[:1000]) + c.compress(bytearray(payload[1000:])) + c.flush()
    d = _lzma.LZMADecompressor(format=_lzma.FORMAT_AUTO)
    out = d.decompress(xz)
    print("xz_chk", chk, len(xz), out == payload, d.check, d.eof, d.needs_input)

# 4. FORMAT_ALONE (auto-detected)
ca = _lzma.LZMACompressor(format=_lzma.FORMAT_ALONE, preset=2)
alone = ca.compress(memoryview(payload)) + ca.flush()
da = _lzma.LZMADecompressor(format=_lzma.FORMAT_AUTO)
print("alone:", len(alone), da.decompress(alone) == payload, da.check, da.eof)

# 5. FORMAT_RAW with multi-filter chain (DELTA + LZMA2) and zipfile-style LZMA1
filters_chain = [{"id": _lzma.FILTER_DELTA, "dist": 2}, {"id": _lzma.FILTER_LZMA2, "preset": 1}]
cr = _lzma.LZMACompressor(format=_lzma.FORMAT_RAW, filters=filters_chain)
raw_data = cr.compress(payload) + cr.flush()
dr = _lzma.LZMADecompressor(format=_lzma.FORMAT_RAW, filters=filters_chain)
print("raw_chain:", len(raw_data), dr.decompress(raw_data) == payload, dr.eof)

lzma1_spec = [{"id": _lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 2, "dict_size": 1 << 16}]
c1 = _lzma.LZMACompressor(format=_lzma.FORMAT_RAW, filters=lzma1_spec)
r1 = c1.compress(payload) + c1.flush()
d1 = _lzma.LZMADecompressor(format=_lzma.FORMAT_RAW, filters=lzma1_spec)
print("raw_lzma1:", len(r1), d1.decompress(r1) == payload, d1.eof)

# 6. Incremental decompression with max_length=0 / max_length=N / unused_data / EOFError
cx = _lzma.LZMACompressor()
xz_trail = cx.compress(payload) + cx.flush() + b"XZ_TRAILER"
dx = _lzma.LZMADecompressor()
print("dx_init:", dx.eof, dx.needs_input, dx.unused_data, dx.check)
print("dx_max0:", dx.decompress(xz_trail, max_length=0), dx.eof, dx.needs_input)
chunks: list[bytes] = []
while not dx.eof:
    chunks.append(dx.decompress(b"", max_length=400))
print("dx_done:", b"".join(chunks) == payload, dx.eof, dx.needs_input, dx.unused_data, dx.check)
check("dx_after_eof", lambda: dx.decompress(b"x"))

# 7. Error cases
check("compress_after_flush", lambda: cx.compress(b"x"))
check("flush_twice", lambda: cx.flush())
check("bad_format", lambda: _lzma.LZMACompressor(format=99))
check("preset_and_filters", lambda: _lzma.LZMACompressor(preset=3, filters=filters_chain))
check("raw_no_filters", lambda: _lzma.LZMACompressor(format=_lzma.FORMAT_RAW))
check("corrupt_xz", lambda: _lzma.LZMADecompressor().decompress(b"not valid xz"))
check("memlimit_tiny", lambda: _lzma.LZMADecompressor(memlimit=1).decompress(xz_trail))

# 8. Finalizer GC stress
for _ in range(30):
    _c = _lzma.LZMACompressor(preset=0)
    _d = _lzma.LZMADecompressor()
gc.collect()
print("LZMA_GC_OK")
