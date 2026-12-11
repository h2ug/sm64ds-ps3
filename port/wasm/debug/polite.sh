#!/bin/bash
# polite.sh CMD [ARGS...]: run a heavy job at low priority, and hold it completely
# still while the player's own game runs: the Linux copy (build-wasm/play, started by
# play-linux.sh), the Windows one under Proton or Wine (walk_window.exe), the PS3 one
# (build-wasm/ps3/play, started by play-ps3.sh), or anything in the player's own RPCS3.
game='^build-wasm/play(-coop)?/sm64ds-linux|^[A-Z]:.*walk_window\.exe|^[^ ]*/rpcs3/app/[^ ]* .*/ps3/play/config/|^/tmp/\.mount_[^ ]*/AppRun\.wrapped'
setsid nice -n 10 "$@" &
job=$!
trap 'pkill -CONT -s $job; pkill -TERM -s $job' INT TERM
held=0
while kill -0 $job 2>/dev/null; do
    if pgrep -f "$game" > /dev/null; then
        # again every second: a held job's children can still have been starting
        pkill -STOP -s $job
        [ $held = 0 ] && echo "polite: the game is running, holding: $1" >&2
        held=1
    elif [ $held = 1 ]; then
        pkill -CONT -s $job
        held=0
    fi
    sleep 1
done
wait $job
