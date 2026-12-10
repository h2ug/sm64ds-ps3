#!/bin/bash
# polite.sh CMD [ARGS...]: run a heavy job at low priority, and hold it completely
# still while the player's own game (build-wasm/play, started by play-linux.sh) runs.
setsid nice -n 10 "$@" &
job=$!
trap 'pkill -CONT -s $job; pkill -TERM -s $job' INT TERM
held=0
while kill -0 $job 2>/dev/null; do
    if pgrep -f "^build-wasm/play/sm64ds-linux" > /dev/null; then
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
