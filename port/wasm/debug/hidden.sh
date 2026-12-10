#!/bin/bash
# hidden.sh [-r] [-f] NAME FRAMES SHOT_EVERY "SCRIPT" [ENV=VALUE ...]
#
# One unattended run of the Linux host: no window, no sound, on a copy of build-wasm/root
# (never the player's own save). Pictures go to $SM64_OUT/NAME/shot_NNNNNN.png, the log to
# $SM64_OUT/NAME.log. They hold game graphics: keep SM64_OUT outside the repository.
#   -r   at real speed (frame rates mean nothing without it); default: as fast as it can
#   -f   keep the FPS counter on if the settings have it (default: off, it spoils pictures)
# The script's entries and every switch: port/wasm/host_linux/testaid.c. Example, title to
# castle grounds and a walk:
#   hidden.sh walk 1600 200 "400:@265,645 700:@84,487 1000-1300:stick=0,1"
# SM64_BIN picks another program.
turbo=1; fps=0
while getopts rf o; do case $o in r) turbo=0;; f) fps=1;; *) exit 2;; esac; done
shift $((OPTIND - 1))
[ $# -ge 4 ] || { sed -n '2,16p' "$0"; exit 2; }
repo=$(cd "$(dirname "$0")/../../.." && pwd)
bin=${SM64_BIN:-$repo/build-wasm/linux/sm64ds-linux}
out=${SM64_OUT:-${TMPDIR:-/tmp}/sm64ds-hidden}
name=$1 frames=$2 every=$3 script=$4; shift 4
root=$out/root.$name
rm -rf "$root" "$out/$name"; mkdir -p "$out/$name"
cp -a "$repo/build-wasm/root" "$root"
[ $fps = 0 ] && sed -i 's/"ShowFps": true/"ShowFps": false/' "$root/settings.json"
env "$@" SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy SM64_HOST_TURBO=$turbo SM64_HOST_FRAMES="$frames" \
    SM64_HOST_SCRIPT="$script" SM64_HOST_SHOTS="$out/$name:$every" \
    timeout 900 "$bin" --root "$root" > "$out/$name.log" 2>&1
echo "== $name: exit $?  $(grep -m1 'wasm trap' "$out/$name.log")"
rm -rf "$root"
