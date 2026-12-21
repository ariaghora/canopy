# Differential test: cffi ABI mode (cdef/dlopen/new/cast/typeof/sizeof/...) runs on
# the native _cffi_backend without --pybridge.  Skipped (identical output) when
# cffi is not installed.
try:
    import cffi
    HAVE_CFFI = True
except ImportError:
    HAVE_CFFI = False

if not HAVE_CFFI:
    print("no cffi")
else:
    ffi = cffi.FFI()
    ffi.cdef("""
        typedef struct { int x; int y; } pt_t;
        typedef struct { char tag; double d; } mixed_t;
        typedef enum { RED = 1, GREEN = 5 } color_t;
        int abs(int);
        double sin(double);
        size_t strlen(const char *);
        void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
    """)
    C = ffi.dlopen(None)
    print(C.abs(-7), C.strlen(b"hello"), round(C.sin(0.0), 3))
    print(ffi.sizeof("pt_t"), ffi.sizeof("mixed_t"), ffi.alignof("pt_t"), ffi.alignof("mixed_t"))
    print(ffi.sizeof("int"), ffi.sizeof("void *"), ffi.sizeof("long"))
    p = ffi.new("pt_t *", {"x": 3, "y": 4})
    print(p.x, p.y, ffi.offsetof("pt_t", "y"))
    p.x = 30
    print(p.x + p.y, ffi.typeof(p), ffi.typeof("pt_t"))
    arr = ffi.new("int[]", [10, 20, 30, 40])
    print(len(arr), arr[2], list(arr), ffi.typeof(arr))
    arr[1] = 99
    print(arr[1], ffi.sizeof(arr))
    s = ffi.new("char[]", b"abc")
    print(ffi.string(s), len(s))
    print(repr(ffi.cast("int", 3.7)), repr(ffi.cast("color_t", 5)))
    print(int(ffi.cast("unsigned char", 300)), ffi.string(ffi.cast("color_t", 5)))
    buf = ffi.new("char[]", 8)
    ffi.memmove(buf, b"xyz", 3)
    print(ffi.buffer(buf, 3)[:], bytes(ffi.buffer(buf, 3)))
    h = ffi.new_handle([1, 2, 3])
    print(ffi.from_handle(h), ffi.typeof(h))
    cb_calls = []

    @ffi.callback("int(const void *, const void *)")
    def cmp(a, b):
        cb_calls.append(1)
        return ffi.cast("int *", a)[0] - ffi.cast("int *", b)[0]

    vals = ffi.new("int[]", [9, 1, 7, 3, 5])
    C.qsort(vals, 5, 4, cmp)
    print(list(vals), len(cb_calls) > 0)
    add = ffi.callback("int(int, int)", lambda a, b: a + b)
    print(add(2, 3), ffi.typeof(add))
    g = ffi.gc(ffi.new("int *", 1), lambda q: None)
    print(g[0])
    pp = ffi.new("char **")
    print(repr(ffi.NULL), pp[0] == ffi.NULL, ffi.typeof(pp))
    a2 = ffi.addressof(p[0])
    print(a2.x)
    # CType.fields returns a fresh list each time (mutating it does not affect future calls)
    t_pt = ffi.typeof("pt_t")
    f1 = t_pt.fields
    f1.append(("bogus", None))
    f2 = t_pt.fields
    print(len(f2), [nm for nm, _ in f2])
    # Exact GC tracing + atomic cd->data survive forced GC cleanly
    import gc
    for i in range(200):
        _tmp = ffi.new("pt_t *", {"x": i, "y": i + 1})
    gc.collect()
    print(p.x, p.y, arr[1], ffi.from_handle(h), add(4, 5))
    for bad in (lambda: ffi.new("nosuch *"), lambda: ffi.cdef("int ;;;"), lambda: p.nope, lambda: arr[10]):
        try:
            bad()
        except Exception as e:
            print(type(e).__name__)
