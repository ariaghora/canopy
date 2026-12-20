# Compile-only (needs a display to run): `import pyray as rl` style window application.
import pyray as rl

rl.init_window(800, 450, "Canopy pyray")
rl.set_target_fps(60)
while not rl.window_should_close():
    rl.begin_drawing()
    rl.clear_background(rl.WHITE)
    rl.draw_text("Congrats! You created your first window!", 190, 200, 20, rl.VIOLET)
    rl.end_drawing()
rl.close_window()
