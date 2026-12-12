#!/bin/bash
# ps3_pkg_run.sh PKG NAME [PAGE_SECONDS]
#
# A package the way a console gets it: installed into the test RPCS3 (build-wasm/ps3/rpcs3, with settings
# of its own, never the player's; ps3_run.sh sets it up) with --installpkg, then started from where it was
# installed, dev_hdd0/game/<title id>/USRDIR, with RPCS3's graphics off. The log goes to
# $SM64_OUT/NAME.log, RPCS3's own to NAME.rpcs3.log, and what the program wrote to the USB stick
# (dev_usb000) next to them. They hold game data: keep SM64_OUT outside the repository.
#   PAGE_SECONDS   the speed test's page closes by itself after so long (default 8): with the graphics
#                  off the system's dialog cannot open, and nobody is there to close it
#   PS3_LIMIT=SECONDS   give up after this long (default 1200)
# RPCS3 ends with an abort after --installpkg (in its own teardown); the install itself is complete.
set -e
[ $# -ge 2 ] || { sed -n '2,14p' "$0"; exit 2; }
pkg=$(realpath "$1"); name=$2; page=${3:-8}
here=$(cd "$(dirname "$0")" && pwd); repo=$(cd "$here/../../.." && pwd)
out=${SM64_OUT:-${TMPDIR:-/tmp}/sm64ds-ps3}
rp=$repo/build-wasm/ps3/rpcs3; cfg=$rp/config/rpcs3
[ -f "$cfg/config.yml" ] || { echo "ps3_pkg_run.sh: run ps3_run.sh once first"; exit 2; }
export XDG_CONFIG_HOME=$rp/config XDG_CACHE_HOME=$rp/cache
mkdir -p "$out"
sed -i -E '/^Video:/,/^[A-Z]/s/^  Renderer: .*/  Renderer: "Null"/' "$cfg/config.yml"
id=$(python3 -c "import sys; print(open(sys.argv[1], 'rb').read(0x40)[0x37:0x40].decode())" "$pkg")
game=$cfg/dev_hdd0/game/$id; usr=$game/USRDIR
rm -rf "$game"
"$here/polite.sh" timeout -k 5 300 "$rp/app/AppRun" --no-gui --headless --installpkg "$pkg" > "$out/$name.install.log" 2>&1 || true
[ -f "$usr/EBOOT.BIN" ] || { echo "ps3_pkg_run.sh: $id was not installed"; tail -20 "$out/$name.install.log"; exit 1; }
echo "== $id installed: $(find "$game" -mindepth 1 | wc -l) files and folders"
echo "SM64_HOST_SPEEDTEST_PAGE=$page" >> "$usr/options.txt"
mkdir -p "$cfg/dev_usb000"; rm -f "$cfg/dev_usb000/"SM64DS*
# bring along the code RPCS3 translated for the build ps3_run.sh last ran (ps3_run.sh does the same)
done=$rp/cache/rpcs3/cache/$id; src=$(ls -dt "$rp/cache/rpcs3/cache/SMDS00001"/ppu-*-EBOOT.BIN 2> /dev/null | head -1)
mkdir -p "$done"
if [ -n "$src" ] && ! ls -d "$done"/ppu-*-EBOOT.BIN > /dev/null 2>&1; then
    "$here/polite.sh" timeout -k 5 60 "$rp/app/AppRun" --no-gui --headless "$usr/EBOOT.BIN" > /dev/null 2>&1 & first=$!
    new=
    while [ -z "$new" ] && kill -0 $first 2> /dev/null; do sleep 0.2; new=$(ls -d "$done"/ppu-*-EBOOT.BIN 2> /dev/null | head -1); done
    kill $first 2> /dev/null || true; wait $first 2> /dev/null || true
    [ -z "$new" ] || cp -n "$src"/v*.obj* "$new"/ 2> /dev/null || true
    rm -f "$usr/sm64ds.log"
fi
code=0
systemd-run --user --scope -q -p MemoryMax=6G -p MemorySwapMax=0 "$here/polite.sh" timeout -k 10 "${PS3_LIMIT:-1200}" \
    "$rp/app/AppRun" --no-gui --headless "$usr/EBOOT.BIN" > "$rp/stdout.log" 2>&1 || code=$?
"$here/ps3_names.py" "$usr/sm64ds.log" > "$out/$name.log" || true
cp "$rp/cache/rpcs3/RPCS3.log" "$out/$name.rpcs3.log"
cp "$cfg/dev_usb000/"SM64DS* "$out/" 2> /dev/null || true
echo "== $name: exit $code  $(grep -c '^\[speed\] part [0-9]* (.*):' "$out/$name.log") parts measured  $(grep -m1 'wasm trap\|fatal' "$out/$name.log")"
