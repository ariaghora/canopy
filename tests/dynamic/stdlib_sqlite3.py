# Differential test: unmodified CPython 3.15.3 Lib/sqlite3 over the native _sqlite3 core.
import sqlite3
import datetime
import gc

print("version types:", type(sqlite3.sqlite_version).__name__, type(sqlite3.sqlite_version_info).__name__,
      len(sqlite3.sqlite_version_info) >= 3)
print("threadsafety:", sqlite3.threadsafety in (0, 1, 3))
print("consts:", sqlite3.PARSE_DECLTYPES, sqlite3.PARSE_COLNAMES, sqlite3.LEGACY_TRANSACTION_CONTROL)
print("keywords:", len(sqlite3.SQLITE_KEYWORDS) > 100, "SELECT" in sqlite3.SQLITE_KEYWORDS)
print("codes:", sqlite3.SQLITE_OK, sqlite3.SQLITE_ERROR, sqlite3.SQLITE_CONSTRAINT, sqlite3.SQLITE_DENY,
      sqlite3.SQLITE_LIMIT_LENGTH, sqlite3.SQLITE_DBCONFIG_DEFENSIVE)

# exception hierarchy
for cls in [sqlite3.Warning, sqlite3.Error, sqlite3.InterfaceError, sqlite3.DatabaseError, sqlite3.DataError,
            sqlite3.OperationalError, sqlite3.IntegrityError, sqlite3.InternalError, sqlite3.ProgrammingError,
            sqlite3.NotSupportedError]:
    print(cls.__name__, [c.__name__ for c in cls.__mro__][:4])
con = sqlite3.connect(":memory:")
print("conn exc attr:", con.Error == sqlite3.Error, con.IntegrityError == sqlite3.IntegrityError)

# basic DDL / DML
cur = con.cursor()
print("init:", cur.description, cur.rowcount, cur.lastrowid, cur.arraysize)
cur.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, score REAL, data BLOB)")
print("create:", cur.description, cur.rowcount, con.in_transaction)
cur.execute("INSERT INTO t(name, score, data) VALUES (?, ?, ?)", ("alice", 1.5, b"\x00\x01"))
print("insert:", cur.rowcount, cur.lastrowid, con.in_transaction)
cur.execute("INSERT INTO t(name, score, data) VALUES (:n, :s, :d)", {"n": "bob", "s": 2, "d": None})
print("insert2:", cur.rowcount, cur.lastrowid)
cur.executemany("INSERT INTO t(name, score) VALUES (?, ?)", [("carol", 3.0), ("dave", 4.0), ("eve", None)])
print("executemany:", cur.rowcount, cur.lastrowid, con.total_changes)
con.commit()
print("after commit:", con.in_transaction)

cur.execute("SELECT id, name, score, data FROM t ORDER BY id")
print("description:", [d[0] for d in cur.description], len(cur.description[0]))
print("fetchone:", cur.fetchone())
print("fetchmany:", cur.fetchmany(2))
cur.arraysize = 2
print("fetchmany default:", cur.fetchmany())
print("fetchall:", cur.fetchall())
print("fetchone end:", cur.fetchone())
for row in con.execute("SELECT name FROM t WHERE score > ? ORDER BY name", (1.9,)):
    print("iter:", row)
print("conn.execute:", con.execute("SELECT count(*) FROM t").fetchone()[0])

# errors
try:
    con.execute("SELEC 1")
except sqlite3.OperationalError as e:
    print("OperationalError:", e, e.sqlite_errorcode, e.sqlite_errorname)
try:
    con.execute("INSERT INTO t(id, name) VALUES (1, 'dup')")
except sqlite3.IntegrityError as e:
    print("IntegrityError:", e, e.sqlite_errorcode, e.sqlite_errorname)
try:
    con.execute("SELECT ?", (1, 2))
except sqlite3.ProgrammingError as e:
    print("ProgrammingError:", e)
try:
    con.execute("SELECT :a", {})
except sqlite3.ProgrammingError as e:
    print("ProgrammingError:", e)
try:
    con.execute("SELECT 1; SELECT 2")
except sqlite3.ProgrammingError as e:
    print("ProgrammingError:", e)
try:
    con.execute("SELECT ?", (object(),))
except sqlite3.ProgrammingError as e:
    print("ProgrammingError:", str(e).startswith("Error binding parameter 1"))

# context manager
con2 = sqlite3.connect(":memory:")
con2.execute("CREATE TABLE x(a)")
with con2:
    con2.execute("INSERT INTO x VALUES (1)")
print("with commit:", con2.execute("SELECT count(*) FROM x").fetchone(), con2.in_transaction)
try:
    with con2:
        con2.execute("INSERT INTO x VALUES (2)")
        raise ValueError("boom")
except ValueError:
    pass
print("with rollback:", con2.execute("SELECT count(*) FROM x").fetchone(), con2.in_transaction)
con2.execute("INSERT INTO x VALUES (3)")
print("in_tx:", con2.in_transaction)
con2.rollback()
print("after rollback:", con2.in_transaction, con2.execute("SELECT count(*) FROM x").fetchone())

# executescript
cur = con2.cursor()
cur.executescript("CREATE TABLE y(b); INSERT INTO y VALUES (10); INSERT INTO y VALUES (20);")
print("script:", con2.execute("SELECT sum(b) FROM y").fetchone())

# isolation_level / autocommit
print("iso:", repr(con2.isolation_level), repr(con2.autocommit))
con2.isolation_level = None
print("iso none:", repr(con2.isolation_level))
con2.isolation_level = "IMMEDIATE"
print("iso:", repr(con2.isolation_level))
try:
    con2.isolation_level = "bogus"
except ValueError as e:
    print("ValueError:", e)
con3 = sqlite3.connect(":memory:", autocommit=False)
print("autocommit False:", con3.autocommit, con3.in_transaction)
con4 = sqlite3.connect(":memory:", autocommit=True)
con4.execute("CREATE TABLE z(a)")
con4.execute("INSERT INTO z VALUES (1)")
print("autocommit True:", con4.autocommit, con4.in_transaction)

# row_factory / Row
con.row_factory = sqlite3.Row
r = con.execute("SELECT 1 AS a, 'x' AS B, 2.5 AS c").fetchone()
print("Row:", tuple(r), r.keys(), r[0], r["a"], r["b"], r[-1], r[0:2], len(r))
print("Row eq:", r == con.execute("SELECT 1 AS a, 'x' AS B, 2.5 AS c").fetchone())
try:
    r["zzz"]
except IndexError as e:
    print("IndexError:", e)
con.row_factory = lambda cursor, row: {d[0]: v for d, v in zip(cursor.description, row)}
print("dict factory:", con.execute("SELECT 1 AS a, 2 AS b").fetchone())
con.row_factory = None

# text_factory
con.text_factory = bytes
print("bytes text:", con.execute("SELECT 'abc'").fetchone())
con.text_factory = lambda b: b.decode().upper()
print("custom text:", con.execute("SELECT 'abc'").fetchone())
con.text_factory = str

# functions
def twice(x):
    return x * 2
con.create_function("twice", 1, twice)
print("function:", con.execute("SELECT twice(21), twice('ab')").fetchone())
con.create_function("det", 1, lambda x: x + 1, deterministic=True)
print("deterministic:", con.execute("SELECT det(1)").fetchone())
def bad(x):
    raise ValueError("bad")
con.create_function("bad", 1, bad)
try:
    con.execute("SELECT bad(1)")
except sqlite3.OperationalError as e:
    print("bad function:", e)

class MySum:
    def __init__(self):
        self.total = 0
    def step(self, v):
        self.total += v
    def finalize(self):
        return self.total
con.create_aggregate("mysum", 1, MySum)
print("aggregate:", con.execute("SELECT mysum(id) FROM t").fetchone())
class WinSum:
    def __init__(self):
        self.s = 0
    def step(self, v):
        self.s += v
    def inverse(self, v):
        self.s -= v
    def value(self):
        return self.s
    def finalize(self):
        return self.s
con.create_window_function("wsum", 1, WinSum)
print("window:", con.execute(
    "SELECT x, wsum(x) OVER (ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM (SELECT 1 AS x UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4)").fetchall())

def rev(a, b):
    return -1 if a > b else (1 if a < b else 0)
con.create_collation("rev", rev)
print("collation:", con.execute("SELECT x FROM (SELECT 'a' AS x UNION ALL SELECT 'c' UNION ALL SELECT 'b') ORDER BY x COLLATE rev").fetchall())

# adapters / converters
class Point:
    def __init__(self, x, y):
        self.x, self.y = x, y
sqlite3.register_adapter(Point, lambda p: "%d;%d" % (p.x, p.y))
sqlite3.register_converter("point", lambda b: Point(*map(int, b.split(b";"))))
con5 = sqlite3.connect(":memory:", detect_types=sqlite3.PARSE_DECLTYPES | sqlite3.PARSE_COLNAMES)
con5.execute("CREATE TABLE p(pt point, d date, ts timestamp)")
con5.execute("INSERT INTO p VALUES (?, ?, ?)", (Point(4, 5), datetime.date(2020, 1, 2), datetime.datetime(2020, 1, 2, 3, 4, 5)))
pt, d, ts = con5.execute("SELECT pt, d, ts FROM p").fetchone()
print("decltypes:", pt.x, pt.y, d, ts)
print("colnames:", con5.execute('SELECT 7 AS "v [point]" FROM p').description[0][0])
print("adapt:", sqlite3.adapt(Point(1, 2)), sqlite3.adapt(object(), sqlite3.PrepareProtocol, "alt"))
print("adapters/converters:", (Point, sqlite3.PrepareProtocol) in sqlite3.adapters, "POINT" in sqlite3.converters)

# misc
print("complete:", sqlite3.complete_statement("SELECT 1;"), sqlite3.complete_statement("SELECT 1"))
sqlite3.enable_callback_tracebacks(False)
print("authorizer:", end=" ")
con.set_authorizer(lambda action, a1, a2, db, trig: sqlite3.SQLITE_DENY)
try:
    con.execute("SELECT 1")
except sqlite3.DatabaseError as e:
    print(type(e).__name__, e)
con.set_authorizer(None)
traced = []
con.set_trace_callback(traced.append)
con.execute("SELECT ?", (42,))
con.set_trace_callback(None)
print("trace:", traced)
print("limit:", con.getlimit(sqlite3.SQLITE_LIMIT_LENGTH) > 0)

# blob
con6 = sqlite3.connect(":memory:")
con6.execute("CREATE TABLE b(data BLOB)")
con6.execute("INSERT INTO b VALUES (zeroblob(8))")
with con6.blobopen("b", "data", 1) as bl:
    print("blob:", len(bl), bl.tell())
    bl.write(b"abcd")
    bl.seek(0)
    print("read:", bl.read(2), bl.read())
    bl[0] = 90
    print("getitem:", bl[0], bl[0:4])
print("blob row:", con6.execute("SELECT data FROM b").fetchone())

# iterdump
con7 = sqlite3.connect(":memory:")
con7.executescript("CREATE TABLE q(a INTEGER, b TEXT); INSERT INTO q VALUES (1,'x'); INSERT INTO q VALUES (2,'y');")
for line in con7.iterdump():
    print(line)

# close behaviour
cur = con7.cursor()
con7.close()
try:
    con7.execute("SELECT 1")
except sqlite3.ProgrammingError as e:
    print("closed:", e)
try:
    cur.execute("SELECT 1")
except sqlite3.ProgrammingError as e:
    print("closed cursor:", e)

# executemany error handling and rollback
con8 = sqlite3.connect(":memory:")
con8.execute("CREATE TABLE uniq(k INTEGER PRIMARY KEY, v TEXT)")
try:
    with con8:
        con8.executemany("INSERT INTO uniq VALUES (?, ?)", [(1, "a"), (2, "b"), (1, "dup")])
except sqlite3.IntegrityError as e:
    print("executemany err:", type(e).__name__, e.sqlite_errorname)
print("executemany after rollback:", con8.execute("SELECT * FROM uniq").fetchall())
con8.close()

# GC cleanup stress (unclosed and closed connections, cursors, blobs)
for i in range(60):
    c_tmp = sqlite3.connect(":memory:")
    c_tmp.execute("CREATE TABLE g(x INTEGER, b BLOB)")
    c_tmp.execute("INSERT INTO g VALUES (?, zeroblob(4))", (i,))
    cur_tmp = c_tmp.execute("SELECT x FROM g")
    if i % 3 == 0:
        cur_tmp.fetchone()
        bl_tmp = c_tmp.blobopen("g", "b", 1)
        bl_tmp.write(b"test")
        if i % 6 == 0:
            bl_tmp.close()
    if i % 2 == 0:
        c_tmp.close()
gc.collect()
print("gc stress ok")
