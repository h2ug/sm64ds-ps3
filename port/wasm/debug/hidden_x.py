#!/usr/bin/env python3
"""hidden_x.py WIDTHxHEIGHT CMD [ARGS...]: run CMD on an X display nobody sees.

For programs that will not run without a window, such as RPCS3 with a picture. The display is
a Xephyr inside a window that is never put on the screen; take a look with
    xwd -silent -root -display $DISPLAY | convert xwd:- shot.png
from inside CMD. Vulkan there means Mesa's software driver (VK_ICD_FILENAMES, lvp_icd): the
graphics card's own driver wants the real display."""
import os
import subprocess
import sys
import time

from Xlib import X, display


def main():
    if len(sys.argv) < 3 or "x" not in sys.argv[1]:
        sys.exit(__doc__)
    w, h = (int(v) for v in sys.argv[1].split("x"))
    real = display.Display()
    root = real.screen().root
    # never mapped, so never shown; override-redirect keeps window managers from caring
    win = root.create_window(0, 0, w, h, 0, real.screen().root_depth, X.InputOutput, X.CopyFromParent,
                             override_redirect=1)
    real.sync()
    n = next(i for i in range(20, 99) if not os.path.exists("/tmp/.X11-unix/X%d" % i))
    x = subprocess.Popen(["Xephyr", ":%d" % n, "-parent", "0x%x" % win.id, "-screen", "%dx%d" % (w, h), "-ac", "-br",
                          "-noreset", "-nolisten", "tcp"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(50):
            if os.path.exists("/tmp/.X11-unix/X%d" % n) or x.poll() is not None:
                break
            time.sleep(0.1)
        if x.poll() is not None:
            sys.exit("hidden_x.py: Xephyr does not start")
        env = dict(os.environ, DISPLAY=":%d" % n)
        env.pop("WAYLAND_DISPLAY", None)
        return subprocess.call(sys.argv[2:], env=env)
    finally:
        x.terminate()
        x.wait()
        win.destroy()
        real.close()


if __name__ == "__main__":
    sys.exit(main())
