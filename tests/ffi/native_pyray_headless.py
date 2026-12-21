# Headless pyray/raylib parity test: compiled WITHOUT --pybridge against the native
# _cffi_backend and the precompiled raylib._raylib_cffi extension.  No window is opened.
import pyray as pr
from pyray import *

print(pr.color_to_int(pr.WHITE))
c = pr.get_color(0xFF8000FF)
print(c.r, c.g, c.b, c.a)
ca = pr.color_alpha(pr.VIOLET, 0.5)
print(ca.r, ca.g, ca.b, ca.a)
v = pr.vector2_add(pr.Vector2(1.0, 2.0), pr.Vector2(3.0, 4.5))
print(v.x, v.y)
x = pr.vector3_cross_product(pr.Vector3(1.0, 0.0, 0.0), pr.Vector3(0.0, 1.0, 0.0))
print(x.x, x.y, x.z)
m = pr.matrix_identity()
print(m.m0, m.m5, m.m10, m.m15, m.m1)
img = pr.gen_image_color(4, 3, pr.RED)
print(img.width, img.height, img.format)
pr.unload_image(img)
print(pr.text_to_upper("hello pyray"))
r = pr.Rectangle(1.0, 2.0, 30.0, 40.0)
print(r.x, r.y, r.width, r.height)
r.width = 99.0
print(r.width)
print(pr.ffi.sizeof("Color"), pr.ffi.sizeof("Vector2"), pr.ffi.sizeof("Matrix"))
print(pr.ffi.typeof(c))
print(vector2_add(Vector2(1.0, 1.0), Vector2(2.0, 2.0)).x)
print(color_to_int(WHITE), get_color(0x00FF00FF).g)


def check_breakout_helpers() -> None:
    print(pr.KEY_LEFT, pr.KEY_RIGHT, pr.KEY_A, pr.KEY_D, pr.KEY_SPACE)
    faded = pr.fade(pr.RED, 0.5)
    print(faded.r, faded.g, faded.b, faded.a)
    pr.set_random_seed(42)
    print(pr.get_random_value(-200, 200), pr.get_random_value(-260, 60))


check_breakout_helpers()
