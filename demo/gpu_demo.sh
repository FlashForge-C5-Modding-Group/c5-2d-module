#!/bin/sh
# Runs gpu_demo in place of the touchscreen's program, which comes back afterwards.
# Won't start during a print, and ends if one starts. Arguments: see gpu_demo.c.
cd "$(dirname "$0")" || exit 1

printing() {
    wget -q -T 3 -O - "http://127.0.0.1:7125/printer/objects/query?print_stats=state" 2>/dev/null |
        grep -q -E '"state": *"(printing|paused)"'
}

if printing; then
    echo "Something prints, not now" >&2
    exit 1
fi

# The loops that start the screen's program again are held while the demo runs
LOOPS=$(ps w | awk '/startup\/scripts\/+4[0-2]-[a-z]+screen.sh/ && !/awk/ {print $1}')
trap 'kill $WATCHER $DEMO 2>/dev/null; for q in $LOOPS; do kill -CONT $q; done' EXIT
trap 'exit 0' INT TERM
for q in $LOOPS; do kill -STOP "$q"; done
kill $(pidof happyscreen) $(pidof grumpyscreen) $(pidof helix-watchdog) $(pidof helix-screen) 2>/dev/null
sleep 1
# The driver needs memory in one piece. After a while cached files lie in between.
echo 3 > /proc/sys/vm/drop_caches

# after Klipper, always
nice -n 10 ./gpu_demo "$@" &
DEMO=$!
(while kill -0 "$DEMO" 2>/dev/null; do
    if printing; then kill "$DEMO"; fi
    sleep 3
done) > /dev/null 2>&1 &
WATCHER=$!
wait "$DEMO"
