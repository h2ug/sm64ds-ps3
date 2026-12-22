#!/bin/bash
# hidden.sh [-r | -d] [-f] [-n] NAME FRAMES SHOT_EVERY "SCRIPT" [ENV=VALUE ...]
#
# One unattended run of the Linux host: no window, no sound, on a copy of build-wasm/root
# (never the player's own save). Pictures go to $SM64_OUT/NAME/shot_NNNNNN.png, the log to
# $SM64_OUT/NAME.log. They hold game graphics: keep SM64_OUT outside the repository.
#   -r   at real speed (frame rates mean nothing without it); default: as fast as it can
#   -d   on a made-up clock: the same run gives the same pictures, to the last pixel
#   -f   keep the FPS counter on if the settings have it (default: off, it spoils pictures)
#   -n   like the PS3 version on its first start: no save, its settings, its window
# The script's entries and every switch: port/wasm/host_common/testaid.c. Example, title to
# castle grounds and a walk:
#   hidden.sh walk 1600 200 "400:@265,645 700:@84,487 1000-1300:stick=0,1"
# SM64_BIN picks another program, SM64_ROOT another folder to copy (one that cart_test.py's "install" made, say).
turbo=1; fps=0; new=0
while getopts rdfn o; do case $o in r) turbo=0;; d) turbo=2;; f) fps=1;; n) new=1;; *) exit 2;; esac; done
shift $((OPTIND - 1))
[ $# -ge 4 ] || { sed -n '2,18p' "$0"; exit 2; }
repo=$(cd "$(dirname "$0")/../../.." && pwd)
bin=${SM64_BIN:-$repo/build-wasm/linux/sm64ds-linux}
out=${SM64_OUT:-${TMPDIR:-/tmp}/sm64ds-hidden}
name=$1 frames=$2 every=$3 script=$4; shift 4
root=$out/root.$name
rm -rf "$root" "$out/$name"; mkdir -p "$out/$name"
cp -a "${SM64_ROOT:-$repo/build-wasm/root}" "$root"
if [ $new = 1 ]; then rm -rf "$root"/save/* "$root"/settings.json*; cp "$repo/port/wasm/host_ps3/settings.json" "$root/"
    export SM64_HOST_WINDOW=1280x720
fi
[ $fps = 0 ] && [ -f "$root/settings.json" ] && sed -i 's/"ShowFps": true/"ShowFps": false/' "$root/settings.json"
env "$@" SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy SM64_HOST_TURBO=$turbo SM64_HOST_FRAMES="$frames" \
    SM64_HOST_SCRIPT="$script" SM64_HOST_SHOTS="$out/$name:$every" \
    timeout 900 "$bin" --root "$root" > "$out/$name.log" 2>&1
echo "== $name: exit $?  $(grep -m1 'wasm trap' "$out/$name.log")"
rm -rf "$root"
