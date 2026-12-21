#!/usr/bin/env python3
"""ps3_program.py OUT TITLEID FILE -- the program of a finished build (build.py --out OUT), signed for an installed title as its package
would have it. Put into the title's folder (ps3_console.sh put TITLEID FILE EBOOT.BIN) it updates the game there and leaves its save
and settings alone.

THE SIGNATURE HOLDS THE FILE'S NAME: signed as anything but EBOOT.BIN, the console refuses to start it (80029533, 2026-12-21). So it is
signed under that name in a folder of its own, and FILE may be called anything."""
import importlib.util, os, shutil, sys, tempfile

out, title_id, target = sys.argv[1:4]
here = os.path.dirname(os.path.abspath(__file__))
path = os.path.join(here, "..", "host_ps3", "build.py")
sys.path.insert(0, os.path.dirname(path))
spec = importlib.util.spec_from_file_location("ps3build", path)
b = importlib.util.module_from_spec(spec)
spec.loader.exec_module(b)
elf = os.path.join(out, "obj", "sm64ds.ready.elf")
data = open(elf, "rb").read()
home = ("/dev_hdd0/game/%s/USRDIR" % b.TITLE_ID).encode()
if data.count(home) != 1:
    sys.exit("%s is in the program %d times, not once" % (home.decode(), data.count(home)))
with tempfile.TemporaryDirectory() as d:
    mine, signed = os.path.join(d, "program.elf"), os.path.join(d, "EBOOT.BIN")
    with open(mine, "wb") as f:
        f.write(data.replace(home, ("/dev_hdd0/game/%s/USRDIR" % title_id).encode()))
    b.gen.run([b.TOOL + "make_self_npdrm", mine, signed, "UP0001-%s_00-0000000000000000" % title_id])
    shutil.copyfile(signed, target)
print("%s: %d bytes, from %s" % (target, os.path.getsize(target), elf))
