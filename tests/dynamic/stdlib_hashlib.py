"""Differential test for unmodified CPython 3.15.3 Lib/hashlib.py backed by on-demand OpenSSL _hashlib."""
import hashlib
import _hashlib
import io

# Named constructors + streaming update + copy + digest/hexdigest
for name, fn in [
    ("md5", hashlib.md5),
    ("sha1", hashlib.sha1),
    ("sha224", hashlib.sha224),
    ("sha256", hashlib.sha256),
    ("sha384", hashlib.sha384),
    ("sha512", hashlib.sha512),
    ("sha3_224", hashlib.sha3_224),
    ("sha3_256", hashlib.sha3_256),
    ("sha3_384", hashlib.sha3_384),
    ("sha3_512", hashlib.sha3_512),
]:
    h1 = fn(b"canopy ")
    h2 = h1.copy()
    h1.update(b"openssl")
    h2.update(b"different")
    hn = hashlib.new(name, b"canopy openssl")
    assert h1.digest() == hn.digest()
    assert h1.hexdigest() == hn.hexdigest()
    assert h1.digest() != h2.digest()
    print(name, h1.digest_size, h1.block_size, h1.hexdigest()[:16])

# XOF (SHAKE)
for name, fn in [("shake_128", hashlib.shake_128), ("shake_256", hashlib.shake_256)]:
    hx = fn(b"canopy shake")
    print(name, hx.digest_size, hx.hexdigest(16), hx.digest(8).hex())

# PBKDF2-HMAC & scrypt
dk = hashlib.pbkdf2_hmac("sha256", b"password", b"salt", 1000, dklen=32)
print("pbkdf2:", dk.hex())
sk = hashlib.scrypt(b"password", salt=b"salt", n=16, r=8, p=1, dklen=32)
print("scrypt:", sk.hex())

# HMAC & compare_digest
hd = _hashlib.hmac_digest(b"secret", b"message", "sha256")
hm = _hashlib.hmac_new(b"secret", b"mess", "sha256")
hm.update(b"age")
assert hm.digest() == hd
print("hmac:", hd.hex()[:24], _hashlib.compare_digest(hd, hm.digest()), _hashlib.compare_digest(b"ab", b"ac"))

# file_digest
fd = hashlib.file_digest(io.BytesIO(b"canopy file digest test"), "sha256")
print("file_digest:", fd.hexdigest())
print("OK")
