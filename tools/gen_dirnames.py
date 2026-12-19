#!/usr/bin/env python3
"""Writes runtime/rt_dirnames.inc: the names dir() gives, on the CPython that runs this script, for each builtin type the runtime reports
attribute errors for, and for a plain class, an instance of it, and a class derived from Exception.

    python3 tools/gen_dirnames.py runtime/rt_dirnames.inc

CPython adds "Did you mean '.x' instead of '.y'?" to the display of an uncaught AttributeError by comparing the missing name with dir(obj);
runtime/rt_suggest.inc does the same with these tables (and with the real attributes of a user class).
"""

import sys


class C:
    pass


class E(Exception):
    pass


KINDS = [
    ("int", dir(5)), ("bool", dir(True)), ("float", dir(1.5)), ("complex", dir(1j)), ("NoneType", dir(None)),
    ("str", dir("")), ("list", dir([])), ("tuple", dir(())), ("dict", dir({})),
    ("set", dir(set())), ("frozenset", dir(frozenset())), ("bytes", dir(b"")),
    ("bytearray", dir(bytearray())), ("range", dir(range(1))),
    ("object_inst", dir(C())), ("object_cls", dir(C)), ("exc_inst", dir(E())), ("exc_cls", dir(E)),
]


def main() -> None:
    out = [
        "/* canopy runtime: the names dir() gives for each builtin type, for a plain class, an instance of it, and for a class derived from",
        " * Exception, as of the CPython that generated this file (tools/gen_dirnames.py, run on python3 3.15.3). It feeds the 'Did you mean'",
        " * suggestion that CPython adds to an uncaught AttributeError (rt_suggest.inc). The names of one type are sorted, as dir() sorts them.",
        " * Included by rt.c. Do not edit: run `python3 tools/gen_dirnames.py runtime/rt_dirnames.inc`. */",
        "",
    ]
    for name, names in KINDS:
        out.append("static const char *const dn_%s[] = {" % name)
        line = "   "
        for n in names:
            item = ' "%s",' % n
            if len(line) + len(item) > 140:
                out.append(line)
                line = "   "
            line += item
        out.append(line + " NULL };")
    out.append("")
    out.append("static const struct { const char *type; const char *const *names; } dn_types[] = {")
    for name, _ in KINDS:
        out.append('    { "%s", dn_%s },' % (name, name))
    out.append("};")
    with open(sys.argv[1], "w") as f:
        f.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
