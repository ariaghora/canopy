import importlib.resources as ir
import os
import respkg

print("val:", respkg.VALUE)
print("spec:", respkg.__spec__ is not None, respkg.__spec__.name, respkg.__spec__.has_location)
root = ir.files("respkg")
target = root.joinpath("__init__.py")
with ir.as_file(target) as p:
    print("exists:", os.path.isfile(str(p)), os.path.basename(str(p)))
    print("text:", p.read_text(encoding="utf-8").strip())
