# Rebinding a module-level def via `global f` inside a function (e.g. urllib3.util.wait.wait_for_socket).

calls: list[str] = []


def impl_fast(x, scale=1):
    calls.append("fast")
    return x * scale


def impl_slow(x, scale=1):
    calls.append("slow")
    return x + scale


def dispatch(x, scale=1):
    global dispatch
    calls.append("dispatch")
    if x > 0:
        dispatch = impl_fast
    else:
        dispatch = impl_slow
    return dispatch(x, scale=scale)


def caller(x, scale=2):
    return dispatch(x, scale)


print(caller(5, 3))
print(caller(10, 4))
print(dispatch(7))
print(calls)
print(IOError is OSError, EnvironmentError is OSError)
