import binascii
import builtins
import logging
import sys
import time


class Holder:
    conv = time.gmtime
    hexl = binascii.hexlify
    reclimit = sys.getrecursionlimit
    bi_len = builtins.len
    bi_abs = builtins.abs
    bi_min = min
    bi_max = max
    bi_hash = hash
    bi_callable = callable
    bi_zip = zip

    def bound_method(self, x):
        return (type(self).__name__, x)


h = Holder()
t0 = h.conv(0)
t1 = Holder.conv(0)
print("gmtime:", t0.tm_year, t0.tm_mon, t0.tm_mday, t0.tm_hour, t1.tm_year)
print("hexl:", h.hexl(b"ab"), Holder.hexl(b"cd"))
print("reclimit_ok:", h.reclimit() > 0, Holder.reclimit() == h.reclimit())
print("builtins:", h.bi_len([1, 2, 3]), h.bi_abs(-7), h.bi_min(3, 1, 2), h.bi_max(3, 1, 2))
print("hash_call:", h.bi_hash(42) == hash(42), h.bi_callable(h.hexl), list(h.bi_zip([1, 2], ["a", "b"])))
print("bound:", h.bound_method(99))


# super() lookup of native function on base class must not bind self
class SubHolder(Holder):
    def run_super(self):
        return super().conv(0).tm_year, super().hexl(b"ef"), super().bound_method(5)


print("super:", SubHolder().run_super())


# metaclass holding native function must not bind cls
class Meta(type):
    conv = time.gmtime
    def cls_meth(cls):
        return cls.__name__


class WithMeta(metaclass=Meta):
    pass


print("meta:", WithMeta.conv(0).tm_year, WithMeta.cls_meth())


# logging.Formatter uses `converter = time.localtime` as a class attribute
rec = logging.LogRecord("test", logging.ERROR, "app.py", 10, "Exception on %s", ("/favicon.ico",), None)
rec.created = 0.0
fmt_utc = logging.Formatter("%(asctime)s %(levelname)s %(name)s: %(message)s", "%Y-%m-%d %H:%M:%S")
fmt_utc.converter = time.gmtime
print("log_utc:", fmt_utc.format(rec))

# Default converter (time.localtime on Formatter class) must also format without TypeError
fmt_def = logging.Formatter("%(levelname)s:%(message)s", "%Y-%m-%d")
s_def = fmt_def.format(rec)
ts_def = fmt_def.formatTime(rec, "%Y")
print("log_def:", s_def, len(ts_def) == 4 and ts_def.isdigit())
