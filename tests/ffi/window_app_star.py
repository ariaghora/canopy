# Compile-only (needs a display to run): `from pyray import *` style window application.
from pyray import *

init_window(800, 450, "Canopy pyray")
set_target_fps(60)
while not window_should_close():
    begin_drawing()
    clear_background(WHITE)
    draw_text("Congrats! You created your first window!", 190, 200, 20, VIOLET)
    end_drawing()
close_window()
