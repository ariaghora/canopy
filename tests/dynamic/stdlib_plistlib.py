# Differential test: unmodified CPython 3.15.3 plistlib against Canopy's pyexpat C core.
import collections
import datetime
import io
import plistlib

# 1. Format constants (including globals().update(PlistFormat.__members__))
print("formats:", plistlib.FMT_XML, plistlib.FMT_BINARY, plistlib.FMT_XML == plistlib.PlistFormat.FMT_XML, plistlib.FMT_BINARY == plistlib.PlistFormat.FMT_BINARY, id(plistlib.FMT_XML) == id(plistlib.PlistFormat.FMT_XML), id(plistlib.FMT_BINARY) == id(plistlib.PlistFormat.FMT_BINARY))

# 2. Comprehensive data types round-trip in BOTH XML and BINARY formats
sample = {
    "string_ascii": "hello world",
    "string_unicode": "日本語 café 🌍",
    "string_special": '<tag attr="1">&amp;\'\"</tag>',
    "int_zero": 0,
    "int_pos": 42,
    "int_neg": -123456789,
    "int_big": 2**60 + 7,
    "float_val": 3.141592653589793,
    "bool_t": True,
    "bool_f": False,
    "bytes_empty": b"",
    "bytes_bin": bytes(range(64)),
    "date": datetime.datetime(2026, 12, 20, 15, 30, 45),
    "array": [1, "two", True, False, b"raw", {"nested": [10, 20]}],
    "empty_dict": {},
    "empty_list": [],
}

xml_bytes = plistlib.dumps(sample, fmt=plistlib.FMT_XML, sort_keys=True)
xml_loaded = plistlib.loads(xml_bytes)
print("xml_roundtrip:", xml_loaded == sample)
print("xml_bytes_len:", len(xml_bytes), xml_bytes.startswith(b'<?xml version="1.0"'))

bin_bytes = plistlib.dumps(sample, fmt=plistlib.FMT_BINARY, sort_keys=True)
bin_loaded = plistlib.loads(bin_bytes)
print("bin_roundtrip:", bin_loaded == sample)
print("bin_header:", bin_bytes[:8])

# 3. dump / load with io.BytesIO and automatic format detection
bio_xml = io.BytesIO()
plistlib.dump({"k": [1, 2, 3], "s": "abc"}, bio_xml, fmt=plistlib.FMT_XML)
bio_xml.seek(0)
print("load_xml:", plistlib.load(bio_xml))

bio_bin = io.BytesIO()
plistlib.dump({"k": [1, 2, 3], "s": "abc", "uid": plistlib.UID(42)}, bio_bin, fmt=plistlib.FMT_BINARY)
bio_bin.seek(0)
loaded_uid = plistlib.load(bio_bin)
print("load_bin:", loaded_uid["k"], loaded_uid["s"], loaded_uid["uid"], loaded_uid["uid"].data)

# 4. sort_keys=False and custom dict_type=OrderedDict
unsorted_in = {"z": 1, "a": 2, "m": 3}
ux = plistlib.dumps(unsorted_in, fmt=plistlib.FMT_XML, sort_keys=False)
od = plistlib.loads(ux, dict_type=collections.OrderedDict)
print("ordered_keys:", type(od).__name__, list(od.items()))

# 5. skipkeys=True
sk_bytes = plistlib.dumps({"ok": 1, 999: "skip"}, fmt=plistlib.FMT_XML, skipkeys=True)
print("skipkeys:", plistlib.loads(sk_bytes))

# 6. Security: XML plist with <!ENTITY> declaration must be rejected via EntityDeclHandler
evil_plist = b'''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd" [
  <!ENTITY xxe "boom">
]>
<plist version="1.0"><string>&xxe;</string></plist>'''
try:
    plistlib.loads(evil_plist)
except plistlib.InvalidFileException as e:
    print("entity_rejected:", type(e).__name__, str(e))

# 7. Malformed XML plist raises ExpatError / InvalidFileException
try:
    plistlib.loads(b'<?xml version="1.0"?><plist version="1.0"><dict><key>a</key></plist>')
except Exception as e:
    print("malformed:", type(e).__name__, str(e))

# 8. Control characters in XML plist strings raise ValueError
try:
    plistlib.dumps({"bad": "a\x00b"}, fmt=plistlib.FMT_XML)
except ValueError as e:
    print("ctrl_char:", type(e).__name__, "control characters" in str(e))
