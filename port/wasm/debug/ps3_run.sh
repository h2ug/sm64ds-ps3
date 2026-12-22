#!/bin/bash
# ps3_run.sh [-r | -d] [-f] [-w] NAME FRAMES SHOT_EVERY "SCRIPT" [ENV=VALUE ...]
#
# hidden.sh for the PS3 program: one unattended run in RPCS3, no window, no sound. RPCS3 draws
# nothing (its Null renderer); the pictures are the ones the game hands to the console's screen
# code. They go to $SM64_OUT/NAME/shot_NNNNNN.png, the program's log with function names to
# $SM64_OUT/NAME.log, RPCS3's own to NAME.rpcs3.log. They hold game graphics: keep SM64_OUT
# outside the repository.
#   -r -d -f, the script and the switches: hidden.sh, port/wasm/host_common/testaid.c
#   -w   with the console's picture: RPCS3 draws it in software on a display nobody sees
#        (hidden_x.py), and what is on that screen goes to NAME/screen_NNN.png every 5 seconds
#   PS3_PROF=SECONDS@PICTURE   from that picture on (one that SHOT_EVERY saves), note where the
#                       program is for so many seconds; NAME.prof lists the functions (ps3_prof.c)
#   PS3_ASPECT=4:3      the console's 720x480 4:3 screen instead of the player's RPCS3 setting
#   PS3_VBLANK=50       a screen with so many refreshes a second (60 without it)
#   PS3_BUILT=DIR       another build.py --out folder than build-wasm/ps3
#   PS3_PKG=FILE.pkg    a package, installed the way a console does it, in place of a build's folder
#   PS3_KEEP=1          go on with the game's folder as the last run left it
#   PS3_STICK="SECONDS:FILE ..."   what is on the USB stick (dev_usb000): each FILE from so many seconds after
#                       the program's first page on; 0: before it starts. For the first start of the package
#                       for everybody (host_ps3/first.c). No dump from an earlier run is left on the stick.
#   PS3_FTP="SECONDS:FILE ..."     the same for the console's /dev_hdd0/packages, where each FILE grows by 4 MB a second and
#                       rests for 2 s after 6 MB, as one does that is sent there over the network; 0: it is there whole
#   PS3_LIMIT=SECONDS   give up after this long (default 900; the first run after a change to the
#                       module has 15 MB of code to translate, which takes minutes)
#
# RPCS3 runs from build-wasm/ps3/rpcs3 with settings and firmware of its own, never the
# player's. The first use sets that up from the player's files, which are only read:
#   RPCS3_APPIMAGE=/path/to/rpcs3.AppImage ps3_run.sh ...
set -e
turbo=1; fps=0; show=0
while getopts rdfw o; do case $o in r) turbo=0;; d) turbo=2;; f) fps=1;; w) show=1;; *) exit 2;; esac; done
shift $((OPTIND - 1))
[ $# -ge 4 ] || { sed -n '2,29p' "$0"; exit 2; }
here=$(cd "$(dirname "$0")" && pwd); repo=$(cd "$here/../../.." && pwd)
ps3=$repo/build-wasm/ps3; built=${PS3_BUILT:-$ps3}; rp=$ps3/rpcs3; cfg=$rp/config/rpcs3
out=${SM64_OUT:-${TMPDIR:-/tmp}/sm64ds-ps3}
name=$1 frames=$2 every=$3 script=$4; shift 4
id=SMDS00001
[ -z "${PS3_PKG:-}" ] || id=$(python3 -c "import sys; print(open(sys.argv[1], 'rb').read(0x40)[0x37:0x40].decode())" "$PS3_PKG")
game=$cfg/dev_hdd0/game/$id; usr=$game/USRDIR; inside=/dev_hdd0/game/$id/USRDIR

if [ ! -x "$rp/app/AppRun" ]; then
    [ -n "$RPCS3_APPIMAGE" ] || { echo "ps3_run.sh: set RPCS3_APPIMAGE once"; exit 2; }
    mkdir -p "$rp"; (cd "$rp" && "$(realpath "$RPCS3_APPIMAGE")" --appimage-extract > /dev/null && rm -rf app && mv squashfs-root app)
fi
player=$HOME/.config/rpcs3
mkdir -p "$game" "$rp/cache" "$cfg/input_configs/global"
[ -d "$cfg/dev_flash" ] || cp -a "$player/dev_flash" "$cfg/"
# the player's settings, but silent, offline, without a pad and with nothing to draw (or Mesa to draw it)
draw='"Null"'; [ $show = 0 ] || draw=Vulkan
sed -E '/^Video:/,/^[A-Z]/s/^  Renderer: .*/  Renderer: '"$draw"'/
        s/^    Adapter: .*/    Adapter: ""/; s/^  Start games in fullscreen mode: .*/  Start games in fullscreen mode: true/
        s/^  Shader Mode: .*/  Shader Mode: Async Recompiler (multi-threaded)/
        /^Audio:/,/^[I]/s/^  (Renderer|Music Handler): .*/  \1: "Null"/
        s/^  (Keyboard|Mouse): .*/  \1: "Null"/
        s/^  Internet enabled: .*/  Internet enabled: Disconnected/; s/^  PSN status: .*/  PSN status: Disconnected/
        s/^  Exit RPCS3 when process finishes: .*/  Exit RPCS3 when process finishes: true/' \
    "$player/config.yml" > "$cfg/config.yml"
# PS3_ASPECT=4:3: the console's own screen (720x480, 4:3), as on an older television
[ "${PS3_ASPECT:-}" != 4:3 ] || sed -i -E 's/^  Resolution: .*/  Resolution: 720x480/; s/^  Aspect ratio: .*/  Aspect ratio: 4:3/' "$cfg/config.yml"
[ -z "${PS3_VBLANK:-}" ] || sed -i -E "s/^  Vblank Rate: .*/  Vblank Rate: $PS3_VBLANK/" "$cfg/config.yml"
mkdir -p "$cfg/GuiConfigs"    # no welcome box, no look for updates
printf '[main_window]\ninfoBoxEnabledWelcome=false\ncheckUpdateStart=false\n' > "$cfg/GuiConfigs/CurrentSettings.ini"
printf 'Player 1 Input:\n  Handler: "Null"\n  Device: "Null"\n' > "$cfg/input_configs/global/Default.yml"

export XDG_CONFIG_HOME=$rp/config XDG_CACHE_HOME=$rp/cache
if [ -n "${PS3_KEEP:-}" ]; then
    :
elif [ -n "${PS3_PKG:-}" ]; then
    # RPCS3 ends with an abort after --installpkg (in its own teardown); the install itself is complete
    rm -rf "$game"
    "$here/polite.sh" timeout -k 5 300 "$rp/app/AppRun" --no-gui --headless --installpkg "$(realpath "$PS3_PKG")" > "$rp/install.log" 2>&1 || true
    [ -f "$usr/EBOOT.BIN" ] || { echo "ps3_run.sh: $id was not installed"; tail -20 "$rp/install.log"; exit 1; }
    echo "== $id installed: $(find "$game" -type f | wc -l) files, $(du -sm "$game" | cut -f1) MB"
else
    # a fresh copy of the game each time: no save, default settings
    rsync -a --delete --exclude /USRDIR/sm64ds.log\* "$built/game/" "$game/"
fi
[ $fps = 1 ] || [ ! -f "$usr/settings.json" ] || sed -i 's/"ShowFps": true/"ShowFps": false/' "$usr/settings.json"
mkdir -p "$usr/shots"; rm -f "$usr/sm64ds.log"
{ echo "SM64_HOST_TURBO=$turbo"; echo "SM64_HOST_FRAMES=$frames"; echo "SM64_HOST_SCRIPT=$script"
  echo "SM64_HOST_SHOTS=$inside/shots:$every"; for v in "$@"; do echo "$v"; done; } > "$usr/options.txt"

rm -rf "${out:?}/$name"; mkdir -p "$out/$name" "$cfg/dev_usb000" "$cfg/dev_hdd0/packages"
rm -f "$cfg/dev_usb000/"*.[nN][dD][sS] "$cfg/dev_hdd0/packages/"*.[nN][dD][sS]
# RPCS3 keeps the code it has translated in a folder for each build, in pieces named by their content.
# Most pieces of a new build are the old ones (host_ps3/build.py, gates): let it make the new folder,
# stop it, and bring them along. The last three builds stay.
done=$rp/cache/rpcs3/cache/$id; mark=$done/seen.$(sha1sum < "$usr/EBOOT.BIN" | cut -c1-16); mkdir -p "$done"
if [ ! -e "$mark" ]; then
    last=$(ls -dt "$done"/ppu-*-EBOOT.BIN 2> /dev/null | head -1)
    if [ -n "$last" ]; then
        touch "$done/before"
        "$here/polite.sh" timeout -k 5 60 "$rp/app/AppRun" --no-gui --headless "$usr/EBOOT.BIN" > /dev/null 2>&1 & first=$!
        new=
        while [ -z "$new" ] && kill -0 $first 2> /dev/null; do
            sleep 0.2
            new=$(find "$done" -maxdepth 1 -name 'ppu-*-EBOOT.BIN' -newer "$done/before" ! -path "$last" | head -1)
        done
        kill $first 2> /dev/null || true; wait $first 2> /dev/null || true
        [ -z "$new" ] || cp -n "$last"/v*.obj* "$new"/
        rm -f "$done/before" "$usr/sm64ds.log"
    fi
    touch "$mark"
    ls -dt "$done"/ppu-*-EBOOT.BIN 2> /dev/null | tail -n +4 | xargs -r rm -rf
fi
# with a ceiling: RPCS3 can eat all the memory there is (software shaders did, 2026-12-10)
run=(systemd-run --user --scope -q -p MemoryMax=6G -p MemorySwapMax=0
     "$here/polite.sh" timeout -k 10 "${PS3_LIMIT:-900}" "$rp/app/AppRun" --no-gui)
if [ -n "$PS3_PROF" ]; then
    [ "$rp/ps3_prof" -nt "$here/ps3_prof.c" ] || cc -O2 -o "$rp/ps3_prof" "$here/ps3_prof.c"
    run=("$rp/ps3_prof" "$usr/shots/shot_$(printf %06d "${PS3_PROF#*@}").png" "${PS3_PROF%@*}" "$out/$name.samples" "${run[@]}")
fi
stick=
if [ -n "${PS3_STICK:-}${PS3_FTP:-}" ]; then
    for s in $PS3_STICK; do [ "${s%%:*}" != 0 ] || cp "${s#*:}" "$cfg/dev_usb000/"; done
    for s in $PS3_FTP; do [ "${s%%:*}" != 0 ] || cp "${s#*:}" "$cfg/dev_hdd0/packages/"; done
    (until grep -q "first start" "$usr/sm64ds.log" 2> /dev/null; do sleep 0.3; done
     for s in $PS3_STICK; do
         [ "${s%%:*}" != 0 ] || continue
         (sleep "${s%%:*}"; cp "${s#*:}" "$cfg/dev_usb000/.coming"; mv "$cfg/dev_usb000/.coming" "$cfg/dev_usb000/$(basename "${s#*:}")") &
     done
     for s in $PS3_FTP; do
         [ "${s%%:*}" != 0 ] || continue
         (sleep "${s%%:*}"; python3 -c 'import sys, time
a, b = open(sys.argv[1], "rb"), open(sys.argv[2], "wb", 0)
while x := a.read(1 << 18): b.write(x); time.sleep(2 if a.tell() == 6 << 20 else 1 / 16)' "${s#*:}" "$cfg/dev_hdd0/packages/$(basename "${s#*:}")") &
     done; wait) & stick=$!
fi
code=0
if [ $show = 0 ]; then
    "${run[@]}" --headless "$usr/EBOOT.BIN" > "$rp/stdout.log" 2>&1 || code=$?
else
    VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json "$here/hidden_x.py" 1280x720 bash -c '
        (n=0; while sleep 5; do n=$((n + 1))
            xwd -silent -root 2> /dev/null | convert xwd:- "$1/screen_$(printf %03d $n).png" 2> /dev/null; done) & eye=$!
        shift; "$@"; code=$?; kill $eye; exit $code' eye "$out/$name" "${run[@]}" "$usr/EBOOT.BIN" > "$rp/stdout.log" 2>&1 || code=$?
fi
[ -z "$stick" ] || kill $stick 2> /dev/null || true
rm -f "$cfg/dev_usb000/"*.[nN][dD][sS] "$cfg/dev_usb000/.coming" "$cfg/dev_hdd0/packages/"*.[nN][dD][sS]
mv "$usr/shots/"* "$out/$name/" 2>/dev/null || true
"$here/ps3_names.py" "$usr/sm64ds.log" > "$out/$name.log" || true
cp "$rp/cache/rpcs3/RPCS3.log" "$out/$name.rpcs3.log"
[ -z "$PS3_PROF" ] || { grep -a "^ps3_prof" "$rp/stdout.log"; "$here/ps3_prof.py" "$out/$name.samples" > "$out/$name.prof"; }
echo "== $name: exit $code  $(ls "$out/$name" | wc -l) pictures  $(grep -m1 'wasm trap' "$out/$name.log")"
