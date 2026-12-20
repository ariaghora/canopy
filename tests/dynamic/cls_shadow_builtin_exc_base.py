# Subclassing a module-defined exception class that shadows a built-in exception name (e.g. requests.exceptions.ConnectionError).


class RequestException(IOError):
    def __init__(self, msg="", *, extra=None):
        self.extra = extra
        super().__init__(msg)


class ConnectionError(RequestException):
    pass


class ProxyError(ConnectionError):
    pass


class Timeout(RequestException):
    pass


class ConnectTimeout(ConnectionError, Timeout):
    pass


e = ProxyError("bad proxy", extra=42)
print(type(e).__name__, isinstance(e, ProxyError), isinstance(e, ConnectionError), isinstance(e, RequestException), isinstance(e, OSError), e.extra, str(e))
t = ConnectTimeout("timed out", extra="net")
print(type(t).__name__, isinstance(t, ConnectionError), isinstance(t, Timeout), isinstance(t, RequestException), t.extra, str(t))
