import sys


class Markup(str):
    pass


def escape(s):
    return Markup(
        str(s)
        .replace(Markup("&"), Markup("&amp;"))
        .replace(Markup(">"), Markup("&gt;"))
        .replace(Markup("<"), Markup("&lt;"))
        .replace(Markup("'"), Markup("&#39;"))
        .replace(Markup('"'), Markup("&#34;"))
    )


class HTTPException(Exception):
    code = 500
    name = "Internal Server Error"
    description = "Internal error."

    def get_body(self):
        return (
            "<!doctype html>\n"
            f"<title>{self.code} {escape(self.name)}</title>\n"
            f"<h1>{escape(self.name)}</h1>\n"
            f"<p>{escape(self.description)}</p>\n"
        )

    def __call__(self, environ, start_response):
        body = self.get_body().encode("utf-8")
        start_response(f"{self.code} {self.name}", [("Content-Type", "text/html; charset=utf-8")])
        return [body]


class NotFound(HTTPException):
    code = 404
    name = "Not Found"
    description = "The requested URL was not found."


class InternalServerError(HTTPException):
    code = 500
    name = "Internal Server Error"
    description = "The server encountered an internal error."


def make_response(rv):
    if callable(rv):
        captured = []
        def start_response(status, headers):
            captured.append((status, headers))
        try:
            chunks = rv({"PATH_INFO": "/favicon.ico"}, start_response)
            return captured[0][0], captured[0][1], b"".join(chunks).decode("utf-8")
        except TypeError as e:
            raise TypeError(f"{e}\nInvalid response: {type(rv).__name__}").with_traceback(sys.exc_info()[2]) from None
    raise TypeError(f"Not callable: {type(rv).__name__}")


for cls in [NotFound, InternalServerError]:
    exc = cls()
    print("meta:", cls.__name__, isinstance(exc, Exception), isinstance(exc, HTTPException), callable(exc))
    status, headers, body = make_response(exc)
    print("resp:", status, headers[0], repr(body))
