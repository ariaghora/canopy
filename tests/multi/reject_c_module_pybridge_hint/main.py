# expect-error: pass --pybridge
# A C extension that is not a CFFI 1.0 module (the file has no _cffi_backend init) is rejected at compile
# time with a hint to pass --pybridge; CFFI 1.0 extensions (raylib, ...) load natively instead.
import fakeext

print(fakeext)
