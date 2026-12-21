#!/bin/bash
# ps3_console.sh COMMAND ... -- a real PS3, over the network: webMAN MOD's web commands and its FTP server.
#
#   status                 reachable or not, and the title id of the game running ("home menu" when none)
#   install PKG            copy PKG to /dev_hdd0/packages and install it; webMAN deletes the copy when the install is done,
#                          which is how this knows it is done
#   put ID FILE [NAME]     copy FILE into /dev_hdd0/game/ID/USRDIR, as NAME (default: its own name)
# DO NOT LET `run` REACH ITS LIMIT: quitting a game over the network was followed by a frozen console on 2026-12-21.
#   run ID [SECONDS]       wait for the user to start ID from the home menu, then for it to end by itself (default 1200 s); past that, quit it to
#                          the home menu. Exit 0: it ended by itself; 3: it had to be quit; 2: it never started;
#                          4: something else was running, so nothing was started
#   fetch ID DIR           the log (sm64ds.log) and the speed test's pages (SM64DS_*.txt) into DIR
#   say TEXT               a notification on the console's screen
#
# `run` is the wake-up call: started in the background, its exit says the console is done.
# NOTHING HERE RESTARTS OR SWITCHES OFF THE CONSOLE (the console runs PS3HEN: after a restart it has to be enabled by hand,
# and webMAN and its FTP server are gone until then). Never add webMAN's reboot.ps3, restart.ps3, shutdown.ps3, a
# "?restart.ps3" suffix or the pad.ps3 "=enter"/"=swap" forms, which all restart it.
# The status page also carries the console's own ids: only the running title id is ever read out of it, and it is not saved.
# THERE IS NO UNINSTALL HERE, ON PURPOSE. Deleting a game's folder over the network (webMAN's delete.ps3, or FTP) does not tell
# the home menu: on 2026-12-12 that left three empty entries that would not start and that the home menu could not delete
# ("imposible acceder al almacenamiento del sistema") until a PARAM.SFO and ICON0.PNG were put back in each folder. A test
# game is installed once, updated with `put`, and deleted by the user from the home menu (triangle, Delete).
# PS3_HOST: the console's address (its network settings show it; it can change with every restart).
set -u
host=${PS3_HOST:?the console\'s address}
web="http://$host"
ftp="ftp://$host"

die() { echo "ps3_console: $*" >&2; exit 1; }
get() { curl -sS --connect-timeout 8 --max-time "${2:-30}" -o /dev/null -w '%{http_code}' "$web$1"; }
enc() { python3 -I -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1]))' "$1"; }
ids() { [[ $1 =~ ^[A-Z]{4}[0-9]{5}$ ]] || die "not a title id: $1"; }
# the title id of the game running, or nothing at the home menu
running() {
    curl -sS --connect-timeout 8 --max-time 20 "$web/cpursx.ps3" 2>/dev/null |
        grep -aoE 'tpl/np/[A-Z0-9]{9}/' | head -1 | cut -d/ -f3
}
names() { curl -sS --connect-timeout 8 --max-time 30 -l "$ftp$1/" 2>/dev/null | tr -d '\r'; }

cmd=${1:-}; shift || true
case "$cmd" in
status)
    code=$(get /index.ps3 20) || true
    [ "$code" = 200 ] || { echo "not reachable (http $code)"; exit 1; }
    r=$(running); echo "reachable; ${r:-home menu}" ;;
install)
    [ $# -eq 1 ] && [ -f "$1" ] || die "install PKG"
    pkg=$1; name=$(basename "$pkg")
    [ -z "$(running)" ] || die "a game is running ($(running)); the installer needs the home menu"
    curl -sS --connect-timeout 8 --max-time 600 -T "$pkg" "$ftp/dev_hdd0/packages/$name" || die "upload failed"
    echo "uploaded $name ($(stat -c %s "$pkg") bytes)"
    code=$(get "/install.ps3/dev_hdd0/packages/$(enc "$name")" 60)
    echo "install asked (http $code)"
    # webMAN keeps the package copy (seen 2026-12-12), so "installed" is: the program is there and the folder has
    # stopped growing for three looks in a row. Then the copy is removed here.
    id=$(dd if="$pkg" bs=1 skip=$((0x37)) count=9 2>/dev/null); ids "$id"
    last=; same=0
    for _ in $(seq 1 120); do          # up to 10 minutes
        sleep 5
        now=$(curl -sS --connect-timeout 8 --max-time 30 "$ftp/dev_hdd0/game/$id/USRDIR/" 2>/dev/null | awk '{print $5, $NF}')
        if grep -q ' EBOOT.BIN$' <<<"$now" && [ "$now" = "$last" ]; then same=$((same + 1)); else same=0; fi
        last=$now
        if [ $same -ge 3 ]; then
            curl -sS --connect-timeout 8 --max-time 60 -o /dev/null -Q "DELE /dev_hdd0/packages/$name" "$ftp/" || true
            echo "installed $id"; exit 0
        fi
    done
    die "the install did not finish in 10 minutes; $name is still in /dev_hdd0/packages" ;;
put)
    [ $# -ge 2 ] && [ -f "$2" ] || die "put ID FILE [NAME]"
    ids "$1"
    curl -sS --connect-timeout 8 --max-time 600 -T "$2" "$ftp/dev_hdd0/game/$1/USRDIR/${3:-$(basename "$2")}" || die "upload failed"
    echo "put $(basename "$2") into $1" ;;
run)
    [ $# -ge 1 ] || die "run ID [SECONDS]"
    ids "$1"; id=$1; limit=${2:-1200}
    r=$(running)
    [ -z "$r" ] || { echo "something else is running ($r); nothing started"; exit 4; }
    # NO REMOTE START. /play.ps3?$id answered 200 on 2026-12-12 and started a different title (FAKE-08), which
    # froze the console until it was forced off. The user starts the title from the XMB; this only waits for it.
    echo "waiting for $id to be started from the XMB (10 minutes at most)"
    t=0
    while [ "$(running)" != "$id" ]; do
        sleep 5; t=$((t + 5))
        [ $t -lt 600 ] || { echo "$id was not started"; exit 2; }
    done
    echo "$id is running"
    t=0
    while [ "$(running)" = "$id" ]; do
        sleep 10; t=$((t + 10))
        if [ $t -ge "$limit" ]; then
            echo "$id still running after $limit s: quitting it"
            get '/xmb.ps3$exit' 30 >/dev/null
            for _ in $(seq 1 12); do sleep 5; [ "$(running)" = "$id" ] || break; done
            [ "$(running)" = "$id" ] && echo "$id is STILL running"
            exit 3
        fi
    done
    echo "$id ended after about $t s" ;;
fetch)
    [ $# -eq 2 ] || die "fetch ID DIR"
    ids "$1"; mkdir -p "$2"
    n=0
    for f in $(names "/dev_hdd0/game/$1/USRDIR" | grep -E '^(sm64ds\.log|SM64DS_.*\.(txt|log))$'); do
        curl -sS --connect-timeout 8 --max-time 120 "$ftp/dev_hdd0/game/$1/USRDIR/$f" -o "$2/$f" && n=$((n + 1))
    done
    echo "fetched $n file(s) into $2" ;;
say)
    [ $# -ge 1 ] || die "say TEXT"
    echo "popup (http $(get "/popup.ps3/$(enc "$*")" 20))" ;;
*)
    sed -n '2,28p' "$0"; exit 1 ;;
esac
