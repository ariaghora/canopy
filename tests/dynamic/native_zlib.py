# Differential test for native `zlib` (CPython 3.15.3 Modules/zlibmodule.c).
import copy
import gc
import zlib
from typing import Any, Callable


def check(label: str, fn: Callable[[], Any]) -> None:
    try:
        r = fn()
        print("OK", label, repr(r))
    except Exception as e:
        print("ERR", label, type(e).__name__)


# 1. Constants & error hierarchy
for cname in [
    "MAX_WBITS",
    "DEFLATED",
    "DEF_MEM_LEVEL",
    "DEF_BUF_SIZE",
    "Z_NO_COMPRESSION",
    "Z_BEST_SPEED",
    "Z_BEST_COMPRESSION",
    "Z_DEFAULT_COMPRESSION",
    "Z_FILTERED",
    "Z_HUFFMAN_ONLY",
    "Z_RLE",
    "Z_FIXED",
    "Z_DEFAULT_STRATEGY",
    "Z_NO_FLUSH",
    "Z_PARTIAL_FLUSH",
    "Z_SYNC_FLUSH",
    "Z_FULL_FLUSH",
    "Z_FINISH",
    "Z_BLOCK",
    "Z_TREES",
]:
    print("const", cname, getattr(zlib, cname))

print("versions:", isinstance(zlib.ZLIB_VERSION, str), isinstance(zlib.ZLIB_RUNTIME_VERSION, str), len(zlib.ZLIB_VERSION) > 0)
print("error:", issubclass(zlib.error, Exception), zlib.error.__module__)

# 2. One-shot compress / decompress across levels, wbits, bufsize, buffer types
payload = b"Canopy zlib differential test! " * 120 + bytes(range(256))
for lvl in [zlib.Z_NO_COMPRESSION, zlib.Z_BEST_SPEED, 6, zlib.Z_BEST_COMPRESSION, zlib.Z_DEFAULT_COMPRESSION]:
    c = zlib.compress(payload, level=lvl)
    d = zlib.decompress(c)
    print("oneshot_lvl", lvl, len(c), d == payload)

for wb in [15, -15, 31, 9, -9, 25]:
    c = zlib.compress(payload, wbits=wb)
    d = zlib.decompress(c, wbits=wb, bufsize=64)
    print("oneshot_wb", wb, len(c), d == payload)

# Auto-detect zlib + gzip with wbits=47
print("auto_zlib:", zlib.decompress(zlib.compress(payload, wbits=15), wbits=47) == payload)
print("auto_gzip:", zlib.decompress(zlib.compress(payload, wbits=31), wbits=47) == payload)
print("bufsize0:", zlib.decompress(zlib.compress(b"hello"), bufsize=0))
print("bytearray:", zlib.decompress(bytearray(zlib.compress(bytearray(b"abc123")))))
print("memview:", zlib.decompress(memoryview(zlib.compress(memoryview(b"xyz789")))))

# 3. Streaming compressobj + zdict + copy + flush modes
zdict = b"Canopy compression shared dictionary prefix 0123456789 " * 4
co = zlib.compressobj(level=6, method=zlib.DEFLATED, wbits=15, memLevel=8, strategy=zlib.Z_DEFAULT_STRATEGY, zdict=zdict)
p1 = co.compress(b"Canopy compression shared dictionary prefix ")
p1 += co.flush(zlib.Z_SYNC_FLUSH)
co2 = co.copy()
co3 = copy.copy(co)
co4 = copy.deepcopy(co)
tail_a = co.compress(b"branch A!") + co.flush(zlib.Z_FINISH)
tail_b = co2.compress(b"branch B!") + co2.flush(zlib.Z_FINISH)
tail_c = co3.compress(b"branch C!") + co3.flush(zlib.Z_FINISH)
tail_d = co4.compress(b"branch D!") + co4.flush(zlib.Z_FINISH)
for tag, stream in [("A", p1 + tail_a), ("B", p1 + tail_b), ("C", p1 + tail_c), ("D", p1 + tail_d)]:
    do_d = zlib.decompressobj(wbits=15, zdict=zdict)
    out = do_d.decompress(stream) + do_d.flush()
    print("zdict_copy", tag, out, do_d.eof)

# Post-finish behavior
print("post_finish_noflush:", co.flush(zlib.Z_NO_FLUSH))
check("post_finish_compress", lambda: co.compress(b"more"))
check("post_finish_flush", lambda: co.flush())
check("post_finish_copy", lambda: co.copy())

# 4. Streaming decompressobj (max_length, unconsumed_tail, unused_data, eof, flush, copy)
stream_full = zlib.compress(payload) + b"TRAILING_EXTRA"
do = zlib.decompressobj()
chunks: list[bytes] = []
chunk1 = do.decompress(stream_full, 100)
chunks.append(chunk1)
print("do_step1:", len(chunk1), len(do.unconsumed_tail) > 0, do.eof, do.unused_data)
do_clone = do.copy()
rem = do.unconsumed_tail
while rem:
    chunks.append(do.decompress(rem, 500))
    rem = do.unconsumed_tail
chunks.append(do.flush())
print("do_done:", b"".join(chunks) == payload, do.eof, do.unused_data, do.unconsumed_tail)
# Clone finishes identically
c_chunks = [chunk1]
c_rem = do_clone.unconsumed_tail
while c_rem:
    c_chunks.append(do_clone.decompress(c_rem))
    c_rem = do_clone.unconsumed_tail
c_chunks.append(do_clone.flush())
print("do_clone:", b"".join(c_chunks) == payload, do_clone.eof, do_clone.unused_data)

# 5. _ZlibDecompressor (used by CPython 3.15.3 Lib/gzip.py)
zd = zlib._ZlibDecompressor(wbits=15)
print("zd_init:", zd.eof, zd.needs_input, zd.unused_data)
out_zd = bytearray()
out_zd.extend(zd.decompress(stream_full, max_length=0))
print("zd_max0:", len(out_zd), zd.eof, zd.needs_input)
while not zd.eof:
    out_zd.extend(zd.decompress(b"", max_length=256))
print("zd_done:", bytes(out_zd) == payload, zd.eof, zd.needs_input, zd.unused_data)
check("zd_after_eof", lambda: zd.decompress(b"x"))

# Raw deflate with zdict on _ZlibDecompressor
raw_co = zlib.compressobj(wbits=-15, zdict=zdict)
raw_stream = raw_co.compress(b"Canopy compression raw zdict test") + raw_co.flush()
zd_raw = zlib._ZlibDecompressor(wbits=-15, zdict=zdict)
print("zd_raw_zdict:", zd_raw.decompress(raw_stream), zd_raw.eof)
zd_none = zlib._ZlibDecompressor(wbits=15, zdict=None)
print("zd_zdict_none:", zd_none.decompress(zlib.compress(b"ok")), zd_none.eof)

# 6. Checksums & combine
a = b"hello "
b = b"world!"
c1 = zlib.crc32(a)
c2 = zlib.crc32(b)
c12 = zlib.crc32(a + b)
print("crc32:", c1, c2, c12, zlib.crc32(b, c1) == c12, zlib.crc32_combine(c1, c2, len(b)) == c12)
a1 = zlib.adler32(a)
a2 = zlib.adler32(b)
a12 = zlib.adler32(a + b)
print("adler32:", a1, a2, a12, zlib.adler32(b, a1) == a12, zlib.adler32_combine(a1, a2, len(b)) == a12)
print("mask_empty:", zlib.crc32(b"", -1), zlib.adler32(b"", 0xFFFFFFFF), zlib.crc32(b"x", 1 << 80))

# 7. Error cases
check("bad_data", lambda: zlib.decompress(b"not valid zlib"))
check("bad_level", lambda: zlib.compress(b"x", level=42))
check("bad_wbits_zdict", lambda: zlib.compressobj(wbits=31, zdict=b""))
check("bad_max_length", lambda: zlib.decompressobj().decompress(b"", -1))
check("bad_flush_len", lambda: zlib.decompressobj().flush(0))
check("bad_combine_neg", lambda: zlib.crc32_combine(0, 0, -1))

# 8. Finalizer GC stress
for _ in range(50):
    _c = zlib.compressobj()
    _d = zlib.decompressobj()
    _z = zlib._ZlibDecompressor()
gc.collect()
print("ZLIB_GC_OK")
