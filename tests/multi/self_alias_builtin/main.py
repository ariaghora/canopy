import excs
from excs import TimeoutError, CancelledError, make_err, builtin_str, str as cstr, bytes as cbytes, basestring

print(excs.TimeoutError is TimeoutError)
print(issubclass(CancelledError, BaseException))
e = make_err()
print(isinstance(e, TimeoutError), type(e).__name__, str(e))
print(builtin_str is str, cstr is str, cbytes is bytes, isinstance("hi", basestring), isinstance(b"hi", basestring))
