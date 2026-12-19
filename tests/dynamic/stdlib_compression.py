# Differential test for unmodified CPython 3.15.3 stdlib compression & archive modules:
# gzip, bz2, lzma, compression.{gzip,bz2,lzma,zlib}, zipfile, tarfile.
import bz2
import copy
import gzip
import io
import lzma
import tarfile
import zipfile
import zlib

raw = b"Canopy unmodified CPython 3.15.3 stdlib compression test! " * 200 + bytes(range(256))

# 1. gzip (one-shot + streaming GzipFile + concatenated members)
gz_bytes = gzip.compress(raw, mtime=0)
print("gzip_oneshot:", len(gz_bytes), gzip.decompress(gz_bytes) == raw)

gbuf = io.BytesIO()
with gzip.GzipFile(filename="data.bin", mode="wb", fileobj=gbuf, mtime=0) as gf:
    gf.write(raw[:3000])
    gf.write(raw[3000:])
gbuf.seek(0)
with gzip.GzipFile(mode="rb", fileobj=gbuf) as gf:
    print("gzip_stream:", gf.read() == raw)

gz_multi = gzip.compress(b"part1-", mtime=0) + gzip.compress(b"part2", mtime=0)
print("gzip_multi:", gzip.decompress(gz_multi))

# 2. bz2 (one-shot + streaming BZ2File + multi-stream)
bz_bytes = bz2.compress(raw)
print("bz2_oneshot:", len(bz_bytes), bz2.decompress(bz_bytes) == raw)

bbuf = io.BytesIO()
with bz2.BZ2File(bbuf, "wb", compresslevel=6) as bf:
    bf.write(raw)
bbuf.seek(0)
with bz2.BZ2File(bbuf, "rb") as bf:
    print("bz2_stream:", bf.read(500) + bf.read() == raw)

print("bz2_multi:", bz2.decompress(bz2.compress(b"alpha-") + bz2.compress(b"beta")))

# 3. lzma (one-shot + streaming LZMAFile + multi-stream + filters)
xz_bytes = lzma.compress(raw, preset=2)
print("lzma_oneshot:", len(xz_bytes), lzma.decompress(xz_bytes) == raw)

xbuf = io.BytesIO()
with lzma.LZMAFile(xbuf, "wb", preset=2) as xf:
    xf.write(raw)
xbuf.seek(0)
with lzma.LZMAFile(xbuf, "rb") as xf:
    print("lzma_stream:", xf.read(700) + xf.read() == raw)

print("lzma_multi:", lzma.decompress(lzma.compress(b"one-", preset=1) + lzma.compress(b"two", preset=1)))

# 4. zipfile (STORED, DEFLATED, BZIP2, LZMA + streaming open + testzip + ZipInfo)
for name, method in [
    ("STORED", zipfile.ZIP_STORED),
    ("DEFLATED", zipfile.ZIP_DEFLATED),
    ("BZIP2", zipfile.ZIP_BZIP2),
    ("LZMA", zipfile.ZIP_LZMA),
]:
    zbuf = io.BytesIO()
    with zipfile.ZipFile(zbuf, "w", compression=method) as zf:
        zi = zipfile.ZipInfo("payload.bin", date_time=(2026, 1, 1, 0, 0, 0))
        zi.compress_type = method
        zf.writestr(zi, raw)
        zi2 = zipfile.ZipInfo("nested/empty.txt", date_time=(2026, 1, 1, 0, 0, 0))
        zi2.compress_type = method
        zf.writestr(zi2, b"")
    zbuf.seek(0)
    with zipfile.ZipFile(zbuf, "r") as zf:
        ok_test = zf.testzip() is None
        names = zf.namelist()
        data1 = zf.read("payload.bin")
        with zf.open("payload.bin") as member:
            data1_stream = member.read(1024) + member.read()
        data2 = zf.read("nested/empty.txt")
        print("zipfile", name, len(zbuf.getvalue()), ok_test, names, data1 == raw, data1_stream == raw, data2)

# 5. tarfile (plain, gz, bz2, xz + auto r:* + TarInfo copy + extractfile)
ti_orig = tarfile.TarInfo("dir/check.bin")
ti_orig.size = len(raw)
ti_orig.mtime = 1700000000
ti_copy = copy.copy(ti_orig)
ti_copy.size = 999
print("tarinfo_copy:", ti_copy.name, ti_orig.size, ti_copy.size, ti_copy.mtime)

for mode_ext in ["", "gz", "bz2", "xz"]:
    tbuf = io.BytesIO()
    with tarfile.open(fileobj=tbuf, mode="w:" + mode_ext) as tf:
        ti1 = tarfile.TarInfo("dir/payload.bin")
        ti1.size = len(raw)
        ti1.mtime = 1700000000
        tf.addfile(ti1, io.BytesIO(raw))
        ti2 = tarfile.TarInfo("dir/empty.txt")
        ti2.size = 0
        ti2.mtime = 1700000000
        tf.addfile(ti2, io.BytesIO(b""))
    tbuf.seek(0)
    with tarfile.open(fileobj=tbuf, mode="r:*") as tf:
        names = tf.getnames()
        f1 = tf.extractfile("dir/payload.bin")
        f2 = tf.extractfile("dir/empty.txt")
        assert f1 is not None and f2 is not None
        print("tarfile", mode_ext or "plain", names, f1.read() == raw, f2.read())

# 6. PEP 784 compression.* aliases (CPython 3.14+/3.15)
import compression.bz2 as cbz2
import compression.gzip as cgzip
import compression.lzma as clzma
import compression.zlib as czlib

print(
    "compression_pkg:",
    czlib.decompress(czlib.compress(b"pep784")) == b"pep784",
    cgzip.decompress(cgzip.compress(b"pep784", mtime=0)) == b"pep784",
    cbz2.decompress(cbz2.compress(b"pep784")) == b"pep784",
    clzma.decompress(clzma.compress(b"pep784", preset=1)) == b"pep784",
)
print("STDLIB_COMPRESSION_OK", zlib.crc32(raw))
