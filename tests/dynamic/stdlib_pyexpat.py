# Differential test: unmodified CPython 3.15.3 xml.parsers.expat against Canopy's pyexpat C core.
import gc
import io
import sys
import pyexpat
import xml.parsers.expat as expat
from xml.parsers.expat import errors as expat_errors, model as expat_model

# 1. Module metadata, submodules, constants, ErrorString
print("ver:", pyexpat.EXPAT_VERSION, pyexpat.version_info, pyexpat.native_encoding)
print("same_mod:", expat.EXPAT_VERSION == pyexpat.EXPAT_VERSION, expat.version_info == pyexpat.version_info)
print("same_err:", id(expat.ExpatError) == id(expat.error), id(expat.ExpatError) == id(pyexpat.ExpatError), issubclass(expat.ExpatError, Exception))
print("err_mod:", expat.ExpatError.__module__, expat.ExpatError.__name__)
print("submods:", id(expat.errors) == id(pyexpat.errors), id(expat.model) == id(pyexpat.model))
print("sys_mods:", id(sys.modules["pyexpat.errors"]) == id(pyexpat.errors), id(sys.modules["pyexpat.model"]) == id(pyexpat.model))
print("sys_xml_mods:", id(sys.modules["xml.parsers.expat.errors"]) == id(expat_errors), id(sys.modules["xml.parsers.expat.model"]) == id(expat_model))
print("features:", pyexpat.features)
print("param_ent:", expat.XML_PARAM_ENTITY_PARSING_NEVER, expat.XML_PARAM_ENTITY_PARSING_UNLESS_STANDALONE, expat.XML_PARAM_ENTITY_PARSING_ALWAYS)
print("model:", expat_model.XML_CTYPE_EMPTY, expat_model.XML_CTYPE_ANY, expat_model.XML_CTYPE_MIXED, expat_model.XML_CTYPE_NAME, expat_model.XML_CTYPE_CHOICE, expat_model.XML_CTYPE_SEQ)
print("quant:", expat_model.XML_CQUANT_NONE, expat_model.XML_CQUANT_OPT, expat_model.XML_CQUANT_REP, expat_model.XML_CQUANT_PLUS)
print("errors_len:", len(expat_errors.codes), len(expat_errors.messages), len(expat_errors.codes) == len(expat_errors.messages))
print("errors_sample:", expat_errors.XML_ERROR_SYNTAX, expat_errors.XML_ERROR_TAG_MISMATCH, expat_errors.XML_ERROR_AMPLIFICATION_LIMIT_BREACH, expat_errors.XML_ERROR_NOT_STARTED)
print("errors_roundtrip:", all(expat_errors.codes[msg] == code for code, msg in expat_errors.messages.items()))
print("error_string:", [expat.ErrorString(c) for c in (0, 1, 2, 7, 11, 43, 44, 45, -1)])

# XMLParserType cannot be directly instantiated
try:
    pyexpat.XMLParserType()
except TypeError as e:
    print("direct_type:", type(e).__name__, str(e))

# 2. ParserCreate arguments & validation
p0 = expat.ParserCreate()
print("defaults:", p0.buffer_text, p0.buffer_size, p0.buffer_used, p0.ordered_attributes, p0.specified_attributes, p0.namespace_prefixes, type(p0.intern).__name__, p0.GetBase(), p0.GetInputContext(), p0.GetReparseDeferralEnabled())
custom_intern = {}
p_kw = expat.ParserCreate(encoding="utf-8", namespace_separator=":", intern=custom_intern)
print("intern_same:", id(p_kw.intern) == id(custom_intern))
for bad_kw in [{"encoding": 123}, {"encoding": "a\x00b"}, {"namespace_separator": "ab"}, {"namespace_separator": 123}, {"intern": 42}]:
    try:
        expat.ParserCreate(**bad_kw)
    except Exception as e:
        print("bad_create:", sorted(bad_kw.keys()), type(e).__name__, str(e))

# 3. Read-only and validated properties
for bad_bs in [0, -5, "x"]:
    try:
        p0.buffer_size = bad_bs
    except Exception as e:
        print("bad_bufsize:", repr(bad_bs), type(e).__name__, str(e))
for ro_attr in ["buffer_used", "intern", "CurrentLineNumber", "ErrorCode"]:
    try:
        setattr(p0, ro_attr, 1)
    except AttributeError:
        print("readonly:", ro_attr)

# 4. Comprehensive test of all 22 handlers, namespaces, content models, DTD, entities, CDATA, PI, comments
events = []
p = expat.ParserCreate(namespace_separator=" ")
p.namespace_prefixes = True
p.StartElementHandler = lambda n, a: events.append(("start", n, sorted(a.items())))
p.EndElementHandler = lambda n: events.append(("end", n))
p.CharacterDataHandler = lambda s: events.append(("char", s))
p.ProcessingInstructionHandler = lambda t, d: events.append(("pi", t, d))
p.CommentHandler = lambda s: events.append(("comment", s))
p.StartCdataSectionHandler = lambda: events.append(("start_cdata",))
p.EndCdataSectionHandler = lambda: events.append(("end_cdata",))
p.StartNamespaceDeclHandler = lambda pfx, uri: events.append(("start_ns", pfx, uri))
p.EndNamespaceDeclHandler = lambda pfx: events.append(("end_ns", pfx))
p.XmlDeclHandler = lambda v, enc, st: events.append(("xml_decl", v, enc, st))
p.StartDoctypeDeclHandler = lambda n, sid, pid, sub: events.append(("start_doctype", n, sid, pid, sub))
p.EndDoctypeDeclHandler = lambda: events.append(("end_doctype",))
p.EntityDeclHandler = lambda *a: events.append(("entity_decl", a))
p.NotationDeclHandler = lambda *a: events.append(("notation_decl", a))
p.AttlistDeclHandler = lambda *a: events.append(("attlist_decl", a))
p.ElementDeclHandler = lambda n, m: events.append(("element_decl", n, m))
p.SkippedEntityHandler = lambda n, pe: events.append(("skipped_entity", n, pe))
p.NotStandaloneHandler = lambda: (events.append(("not_standalone",)), 1)[1]
p.DefaultHandler = lambda s: events.append(("default", s))

doc = b'''<?xml version="1.0" encoding="UTF-8" standalone="no"?>
<!DOCTYPE root [
  <!ELEMENT root (child+, (a|b)*, empty?, any_el, mixed)>
  <!ELEMENT empty EMPTY>
  <!ELEMENT any_el ANY>
  <!ELEMENT mixed (#PCDATA|child)*>
  <!ATTLIST root id ID #IMPLIED attr CDATA "def" req CDATA #REQUIRED>
  <!ENTITY ent "val">
  <!ENTITY ext SYSTEM "http://example.com/ext.xml">
  <!ENTITY ndata_ent SYSTEM "http://example.com/img.gif" NDATA gif>
  <!NOTATION gif SYSTEM "image/gif">
]>
<!-- a comment -->
<?target data?>
<root xmlns="http://default" xmlns:p="http://p" p:a="1" b="2"><![CDATA[cdata]]>hello&ent;&ext;<child/></root>
'''
print("parse_rc:", p.Parse(doc, True))
print("all_handlers_count:", len(events))
for ev in events:
    print("ev:", ev)

# 5. UnparsedEntityDeclHandler
p_ue = expat.ParserCreate()
ue_events = []
p_ue.UnparsedEntityDeclHandler = lambda *a: ue_events.append(a)
p_ue.Parse(b'<!DOCTYPE r [<!ENTITY img PUBLIC "-//pub" "img.gif" NDATA gif>]><r/>', True)
print("unparsed_ent:", ue_events)

# 6. ordered_attributes and specified_attributes (all 4 combinations)
xml_attr = b'<!DOCTYPE r [<!ATTLIST r d CDATA "def">]><r b="2" a="1"/>'
def test_attrs(ord_a, spec_a):
    pa = expat.ParserCreate()
    pa.ordered_attributes = ord_a
    pa.specified_attributes = spec_a
    out = []
    pa.StartElementHandler = lambda n, a: out.append((n, a))
    pa.Parse(xml_attr, True)
    print("attrs:", ord_a, spec_a, out)

for ord_a in (False, True):
    for spec_a in (False, True):
        test_attrs(ord_a, spec_a)

# 7. buffer_text, buffer_size, buffer_used, flushing rules & UTF-8 splits
def test_buf_split(bsize, payload):
    pb = expat.ParserCreate()
    pb.buffer_text = True
    pb.buffer_size = bsize
    chunks = []
    pb.CharacterDataHandler = lambda s: chunks.append(s)
    pb.Parse(payload, True)
    print("buf_split:", bsize, chunks, pb.buffer_used)

for bsize, payload in [(5, b"<r>123&amp;456789</r>"), (5, b"<r>ab&amp;cd&amp;ef</r>"), (3, "<r>α&amp;β&amp;γ</r>".encode("utf-8"))]:
    test_buf_split(bsize, payload)

# Streaming buffer_text flush at end of each Parse() chunk
pb2 = expat.ParserCreate()
pb2.buffer_text = True
chunks2 = []
pb2.CharacterDataHandler = lambda s: chunks2.append(s)
pb2.Parse(b"<r>hel", False)
pb2.Parse(b"lo", False)
pb2.Parse(b"!</r>", True)
print("buf_stream:", chunks2, pb2.buffer_used)

# 8. DefaultHandler vs DefaultHandlerExpand
pd = expat.ParserCreate()
d_ev = []
pd.DefaultHandlerExpand = lambda s: d_ev.append(s)
pd.Parse(b'<!DOCTYPE r [<!ENTITY x "HI">]><r>&x;</r>', True)
print("default_expand:", d_ev)

# 9. SetBase / GetBase, GetInputContext, ExternalEntityRefHandler & ExternalEntityParserCreate
ext_ev = []
pe = expat.ParserCreate()
pe.SetBase("http://example.com/base.xml")
print("base:", pe.GetBase())
pe.ordered_attributes = True
def ext_handler(context, base, sysid, pubid):
    ext_ev.append(("ext", context, base, sysid, pubid, pe.GetInputContext()))
    ep = pe.ExternalEntityParserCreate(context)
    ext_ev.append(("inherited", id(ep.intern) == id(pe.intern), ep.ordered_attributes))
    ep.CharacterDataHandler = lambda s: ext_ev.append(("ext_char", s))
    ep.Parse(b"EXPANDED", True)
    return 1
pe.ExternalEntityRefHandler = ext_handler
pe.CharacterDataHandler = lambda s: ext_ev.append(("char", s))
pe.Parse(b'<!DOCTYPE r [<!ENTITY e SYSTEM "e.xml">]><r>a&e;b</r>', True)
print("ext_events:", ext_ev)
print("ctx_after:", pe.GetInputContext())

# ExternalEntityRefHandler returning 0 -> ExpatError
pe_fail = expat.ParserCreate()
pe_fail.ExternalEntityRefHandler = lambda *a: 0
try:
    pe_fail.Parse(b'<!DOCTYPE r [<!ENTITY e SYSTEM "e.xml">]><r>&e;</r>', True)
except expat.ExpatError as e:
    print("ext_fail:", e.code, e.lineno, e.offset, str(e))

# NotStandaloneHandler returning 0 -> ExpatError
pns = expat.ParserCreate()
pns.NotStandaloneHandler = lambda: 0
try:
    pns.Parse(b'<!DOCTYPE r SYSTEM "ext.dtd"><r/>', True)
except expat.ExpatError as e:
    print("not_standalone_fail:", e.code, str(e))

# 10. Parse with str, bytearray, memoryview, and ParseFile with BytesIO & custom reader
def test_parse_input(label, val):
    px = expat.ParserCreate()
    got = []
    px.CharacterDataHandler = lambda s: got.append(s)
    px.Parse(val, True)
    print("parse_input:", label, got)

for label, val in [("str", "<r>héllo 🌍</r>"), ("bytearray", bytearray(b"<r>ba</r>")), ("memoryview", memoryview(b"<r>mv</r>"))]:
    test_parse_input(label, val)

class ChunkReader:
    def __init__(self, parts):
        self.parts = list(parts)
    def read(self, n):
        return self.parts.pop(0) if self.parts else b""

pf1 = expat.ParserCreate()
pf_ev = []
pf1.StartElementHandler = lambda n, a: pf_ev.append(n)
print("parsefile_bio:", pf1.ParseFile(io.BytesIO(b"<root><a/><b/></root>")), pf_ev)

pf2 = expat.ParserCreate()
pf_ev2 = []
pf2.StartElementHandler = lambda n, a: pf_ev2.append(n)
print("parsefile_custom:", pf2.ParseFile(ChunkReader([b"<x", b"><y/", b"></x>"])), pf_ev2)

# 11. Encodings: latin-1, utf-16, and single-byte cp1252 via UnknownEncodingHandler
def test_enc(label, raw):
    penc = expat.ParserCreate()
    got = []
    penc.CharacterDataHandler = lambda s: got.append(s)
    penc.Parse(raw, True)
    print("enc:", label, got)

for label, raw in [
    ("latin1", b'<?xml version="1.0" encoding="iso-8859-1"?><r>\xe9</r>'),
    ("utf16", '<?xml version="1.0" encoding="utf-16"?><r>é</r>'.encode("utf-16")),
    ("cp1252", '<?xml version="1.0" encoding="cp1252"?><r>€</r>'.encode("cp1252")),
]:
    test_enc(label, raw)

# 12. ExpatError attributes and position tracking
perr = expat.ParserCreate()
try:
    perr.Parse(b"<root>\n  <bad></root>", True)
except expat.ExpatError as e:
    print("err_exc:", str(e), e.args, e.code, e.lineno, e.offset)
    print("err_props:", perr.ErrorCode, perr.ErrorLineNumber, perr.ErrorColumnNumber, perr.ErrorByteIndex)
    print("cur_props:", perr.CurrentLineNumber, perr.CurrentColumnNumber, perr.CurrentByteIndex)

# 13. Security / deferral / DTD methods
psec = expat.ParserCreate()
print("param_ent_rc:", psec.SetParamEntityParsing(expat.XML_PARAM_ENTITY_PARSING_ALWAYS))
print("foreign_dtd:", psec.UseForeignDTD(True))
psec.SetReparseDeferralEnabled(False)
print("reparse:", psec.GetReparseDeferralEnabled())
psec.SetReparseDeferralEnabled(True)
print("reparse2:", psec.GetReparseDeferralEnabled())
psec.SetBillionLaughsAttackProtectionMaximumAmplification(50.0)
psec.SetBillionLaughsAttackProtectionActivationThreshold(4096)
psec.SetAllocTrackerMaximumAmplification(50.0)
psec.SetAllocTrackerActivationThreshold(4096)
for meth, bad in [
    ("SetBillionLaughsAttackProtectionMaximumAmplification", 0.5),
    ("SetBillionLaughsAttackProtectionActivationThreshold", -1),
    ("SetAllocTrackerMaximumAmplification", 0.5),
    ("SetAllocTrackerActivationThreshold", -1),
]:
    try:
        getattr(psec, meth)(bad)
    except Exception as e:
        print("sec_err:", meth, type(e).__name__, str(e))

# 14. CRITICAL: Python exception propagation out of callbacks (no longjmp across libexpat!)
class BoomError(Exception):
    pass

for mode in ["start", "char", "char_buffered", "end", "element_decl", "ext_ent"]:
    pe_cb = expat.ParserCreate()
    if mode == "start":
        def h(n, a):
            raise BoomError("boom-start")
        pe_cb.StartElementHandler = h
        src = b"<a/>"
    elif mode == "char":
        def h(s):
            raise ValueError("boom-char")
        pe_cb.CharacterDataHandler = h
        src = b"<a>hi</a>"
    elif mode == "char_buffered":
        pe_cb.buffer_text = True
        def h(s):
            raise RuntimeError("boom-buffered")
        pe_cb.CharacterDataHandler = h
        src = b"<a>hi</a>"
    elif mode == "end":
        def h(n):
            raise KeyError("boom-end")
        pe_cb.EndElementHandler = h
        src = b"<a></a>"
    elif mode == "element_decl":
        def h(n, m):
            raise BoomError("boom-eldecl")
        pe_cb.ElementDeclHandler = h
        src = b"<!DOCTYPE a [<!ELEMENT a (b,c)*>]><a/>"
    else:
        def h(ctx, b, s, pub):
            raise BoomError("boom-ext")
        pe_cb.ExternalEntityRefHandler = h
        src = b'<!DOCTYPE a [<!ENTITY e SYSTEM "e.xml">]><a>&e;</a>'
    try:
        pe_cb.Parse(src, True)
    except Exception as e:
        print("cb_exc:", mode, type(e).__name__, str(e))

# Non-callable handler raises TypeError
pnc = expat.ParserCreate()
pnc.StartElementHandler = 123
try:
    pnc.Parse(b"<a/>", True)
except TypeError as e:
    print("noncallable:", type(e).__name__, str(e))

# 15. GC stress: allocate & finalize many parsers cleanly
def test_gc_stress():
    total_tags = 0
    for i in range(150):
        pg = expat.ParserCreate()
        pg.buffer_text = True
        seen = []
        pg.StartElementHandler = lambda n, a, s=seen: s.append(n)
        pg.CharacterDataHandler = lambda d, s=seen: s.append(d)
        pg.Parse(f"<item id='{i}'>val{i}</item>".encode("utf-8"), True)
        total_tags += len(seen)
    gc.collect()
    print("gc_stress:", total_tags)

test_gc_stress()
