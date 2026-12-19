# Differential test: unmodified CPython 3.15.3 xml.etree.ElementTree against Canopy's pyexpat C core.
import io
import xml.etree.ElementTree as ET

# 1. Basic parsing, attributes, text, tail, serialization
xml_src = '''<?xml version="1.0" encoding="utf-8"?>
<catalog version="2">
  <book id="bk101" lang="en">
    <author>Gambardella, Matthew</author>
    <title>XML Developer's Guide &amp; Reference</title>
    <price currency="USD">44.95</price>
  </book>
  <book id="bk102" lang="ja">
    <author>山田太郎</author>
    <title>テスト &#x1F600;</title>
    <price currency="JPY">3200</price>
  </book>
</catalog>'''

root = ET.fromstring(xml_src)
print("root:", root.tag, root.attrib, len(root))
for bk in root.findall("book"):
    print("book:", bk.get("id"), bk.get("lang"), bk.findtext("author"), bk.findtext("title"), bk.find("price").text, bk.find("price").get("currency"))

# 2. fromstringlist, XML, XMLID, parse(BytesIO)
r_list = ET.fromstringlist(["<a", ' id="1">', "<b", ' id="2">hi</b>', "</a>"])
print("fromstringlist:", ET.tostring(r_list, encoding="unicode"))
r_id, id_map = ET.XMLID('<root id="r"><child id="c1">x</child><child id="c2">y</child></root>')
print("XMLID:", r_id.tag, sorted((k, v.tag, v.text) for k, v in id_map.items()))
tree = ET.parse(io.BytesIO(xml_src.encode("utf-8")))
print("parse_bio:", tree.getroot().tag, len(list(tree.iter("book"))))

# 3. Tree construction, SubElement, Comment, PI, indent, tostring
doc = ET.Element("doc", {"k": "v"})
doc.append(ET.Comment(" note "))
doc.append(ET.ProcessingInstruction("pi", "arg=1"))
c1 = ET.SubElement(doc, "item", {"n": "1"})
c1.text = "first"
c2 = ET.SubElement(doc, "item", {"n": "2"})
c2.text = "second"
ET.indent(doc, space="  ")
print("built:\n" + ET.tostring(doc, encoding="unicode"))

# 4. Namespaces & register_namespace & XPath queries
ns_xml = '''<ns:root xmlns:ns="http://example.com/ns" xmlns="http://example.com/def">
  <item key="a">one</item>
  <ns:item key="b">two</ns:item>
  <ns:sub><item key="c">three</item></ns:sub>
</ns:root>'''
ns_root = ET.fromstring(ns_xml)
print("ns_root:", ns_root.tag)
ns = {"d": "http://example.com/def", "n": "http://example.com/ns"}
print("ns_find_d:", [e.text for e in ns_root.findall("d:item", ns)])
print("ns_find_n:", [e.text for e in ns_root.findall("n:item", ns)])
print("ns_find_deep:", [e.text for e in ns_root.findall(".//d:item", ns)])
ET.register_namespace("ex", "http://example.com/ns")
print("ns_ser:", ET.tostring(ns_root, encoding="unicode"))

# 5. XMLPullParser streaming with all event types
pull = ET.XMLPullParser(["start", "end", "start-ns", "end-ns", "comment", "pi"])
pull.feed('<r xmlns:x="urn:x"><!--hi--><?p d?><x:a>txt</x:a></r>')
pull_ev = []
for ev, elem in pull.read_events():
    if ev in ("start", "end"):
        pull_ev.append((ev, elem.tag, elem.text))
    elif ev in ("comment", "pi"):
        pull_ev.append((ev, elem.text))
    else:
        pull_ev.append((ev, elem))
pull.close()
print("pull:", pull_ev)

# 6. iterparse from BytesIO
it_ev = []
for ev, elem in ET.iterparse(io.BytesIO(b"<r><a k='1'>x</a><b/></r>"), events=("start", "end")):
    it_ev.append((ev, elem.tag, sorted(elem.attrib.items()), elem.text))
print("iterparse:", it_ev)

# 7. TreeBuilder with insert_comments and insert_pis
tb = ET.TreeBuilder(insert_comments=True, insert_pis=True)
tb_parser = ET.XMLParser(target=tb)
tb_parser.feed("<r><!--c--><?t v?><a/></r>")
tb_root = tb_parser.close()
print("tb_full:", [(c.tag if isinstance(c.tag, str) else c.tag.__name__, c.text) for c in tb_root])

# 8. Custom XMLParser target + exception propagation
class CustomTarget:
    def __init__(self, fail_on=None):
        self.log = []
        self.fail_on = fail_on
    def start(self, tag, attrib):
        if tag == self.fail_on:
            raise ValueError("stop at " + tag)
        self.log.append(("S", tag, sorted(attrib.items())))
    def end(self, tag):
        self.log.append(("E", tag))
    def data(self, data):
        self.log.append(("D", data))
    def close(self):
        return self.log

cp = ET.XMLParser(target=CustomTarget())
cp.feed('<a x="1">hi<b/></a>')
print("custom_target:", cp.close())

cp_err = ET.XMLParser(target=CustomTarget(fail_on="boom"))
try:
    cp_err.feed("<a><boom/></a>")
    cp_err.close()
except ValueError as e:
    print("target_exc:", type(e).__name__, str(e))

# 9. Canonicalization (C14N)
c14n_in = '<root b="2" a="1"><empty/><sub xmlns:z="urn:z" z:k="v">text &amp; more</sub></root>'
print("c14n:", ET.canonicalize(c14n_in))

# 10. ParseError on malformed XML
for bad_xml in ["<root><unclosed></root>", "<bad attr='1' attr='2'/>", "not xml"]:
    try:
        ET.fromstring(bad_xml)
    except ET.ParseError as e:
        print("parse_error:", e.code, e.position, str(e))
