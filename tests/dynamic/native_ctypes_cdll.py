# ctypes.CDLL / CFUNCTYPE / Structure on the on-demand libffi core (no --pybridge).
import ctypes
import math

libc = ctypes.CDLL(None)
libc.abs.argtypes = [ctypes.c_int]
libc.abs.restype = ctypes.c_int
print("abs:", libc.abs(-42), libc.abs(17))

libc.strlen.argtypes = [ctypes.c_char_p]
libc.strlen.restype = ctypes.c_size_t
print("strlen:", libc.strlen(b"hello canopy"))

libc.sin.argtypes = [ctypes.c_double]
libc.sin.restype = ctypes.c_double
print("sin:", round(libc.sin(math.pi / 2), 6))

CMP = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int))


def cmp_fn(a, b):
    return (a[0] > b[0]) - (a[0] < b[0])


arr = (ctypes.c_int * 6)(42, 7, 99, -3, 15, 0)
libc.qsort.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t, CMP]
libc.qsort.restype = None
libc.qsort(arr, 6, ctypes.sizeof(ctypes.c_int), CMP(cmp_fn))
print("qsort:", list(arr))


class Pt(ctypes.Structure):
    _fields_ = [("x", ctypes.c_int), ("y", ctypes.c_int)]


p = Pt(3, 4)
print("struct:", p.x, p.y, ctypes.sizeof(Pt))

buf = ctypes.create_string_buffer(64)
libc.strcpy.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
libc.strcpy.restype = ctypes.c_void_p
libc.strcpy(buf, b"copied")
print("strcpy:", buf.value)
libc.atoi.argtypes = [ctypes.c_char_p]
libc.atoi.restype = ctypes.c_int
print("atoi:", libc.atoi(b"12345"))
