# Differential test for native `_bz2` (CPython 3.15.3 Modules/_bz2module.c).
import _bz2
import gc
from typing import Any, Callable


def check(label: str, fn: Callable[[], Any]) -> None:
    try:
        r = fn()
        print("OK", label, repr(r))
    except Exception as e:
        print("ERR", label, type(e).__name__)


# 1. Empty stream & compress(b"")
c0 = _bz2.BZ2Compressor()
print("empty_compress:", c0.compress(b""))
empty_bz2 = c0.flush()
print("empty_flush:", empty_bz2)
d0 = _bz2.BZ2Decompressor()
print("empty_decomp:", d0.decompress(empty_bz2), d0.eof, d0.needs_input, d0.unused_data)

# 2. Compression levels 1..9 and buffer inputs
payload = b"Canopy _bz2 differential test! " * 150 + bytes(range(256))
for lvl in [1, 5, 9]:
    c = _bz2.BZ2Compressor(lvl)
    out = c.compress(payload[:1000]) + c.compress(bytearray(payload[1000:2500])) + c.compress(memoryview(payload[2500:])) + c.flush()
    d = _bz2.BZ2Decompressor()
    dec = d.decompress(out)
    print("level", lvl, len(out), dec == payload, d.eof, d.needs_input, d.unused_data)

# 3. Incremental decompression with max_length, max_length=0, and unused_data
c_full = _bz2.BZ2Compressor(9)
stream = c_full.compress(payload) + c_full.flush() + b"TRAILING_BYTES"
d = _bz2.BZ2Decompressor()
print("d_init:", d.eof, d.needs_input, d.unused_data)
print("d_max0:", d.decompress(stream, max_length=0), d.eof, d.needs_input)
parts: list[bytes] = []
while not d.eof:
    chunk = d.decompress(b"", max_length=333)
    parts.append(chunk)
print("d_chunked:", b"".join(parts) == payload, d.eof, d.needs_input, d.unused_data)

# 4. 1-byte streaming feed with max_length=7
d_byte = _bz2.BZ2Decompressor()
out_b = bytearray()
for i in range(len(stream)):
    if d_byte.eof:
        break
    out_b.extend(d_byte.decompress(stream[i : i + 1], max_length=7))
    while not d_byte.needs_input and not d_byte.eof:
        out_b.extend(d_byte.decompress(b"", max_length=7))
print("byte_stream:", bytes(out_b) == payload, d_byte.eof)

# 5. Concatenated streams via unused_data
c1 = _bz2.BZ2Compressor()
s1 = c1.compress(b"first stream") + c1.flush()
c2 = _bz2.BZ2Compressor()
s2 = c2.compress(b"second stream") + c2.flush()
da = _bz2.BZ2Decompressor()
r1 = da.decompress(s1 + s2)
db = _bz2.BZ2Decompressor()
r2 = db.decompress(da.unused_data)
print("concat:", r1, r2, da.eof, db.eof, db.unused_data)

# 6. Error handling & unusable state
check("bad_level_0", lambda: _bz2.BZ2Compressor(0))
check("bad_level_10", lambda: _bz2.BZ2Compressor(10))
check("compress_after_flush", lambda: c0.compress(b"x"))
check("flush_twice", lambda: c0.flush())
check("decomp_after_eof", lambda: d.decompress(b"x"))
d_bad = _bz2.BZ2Decompressor()
check("corrupt_data", lambda: d_bad.decompress(b"not a bz2 stream"))
check("unusable_after_err", lambda: d_bad.decompress(b"more"))

# 7. Finalizer GC stress
for _ in range(50):
    _c = _bz2.BZ2Compressor()
    _d = _bz2.BZ2Decompressor()
gc.collect()
print("BZ2_GC_OK")
