TimeoutError = TimeoutError
builtin_str = str
str = str
bytes = bytes
basestring = (str, bytes)

class CancelledError(BaseException):
    pass

def make_err():
    return TimeoutError("boom")
