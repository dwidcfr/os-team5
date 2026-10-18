#!/usr/bin/env bash
# tests/eight_clients.sh — eight clients in the same second, each submitting
# "sleep 2" 10, then wait until all eight are DONE 0. Works against any server,
# so it is also the live answer to "start eight clients at once" at the fair.
#
#   bash tests/eight_clients.sh [server-host] [server-port]    (127.0.0.1 5000)

set -u
cd "$(dirname "$0")/.."
HOST=${1:-127.0.0.1}
PORT=${2:-5000}
C="./client $HOST $PORT"

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

start=$(date +%s.%N)
for i in 1 2 3 4 5 6 7 8; do
    ( $C submit "sleep 2" 10 | head -n 1 >"$T/$i" ) &
done
wait
took=$(echo "$(date +%s.%N) - $start" | bc)

ids=$(cat "$T"/* | sort -u)
echo "$(echo "$ids" | grep -c .) different ids in $(printf %.2f "$took") s: $(echo $ids)"

end=$(( $(date +%s) + 25 ))
while :; do
    left=0
    for id in $ids; do
        [ "$($C status "$id" 2>/dev/null | head -n 1)" = "$id DONE 0" ] || left=$((left + 1))
    done
    [ "$left" -eq 0 ] && { echo "all eight DONE 0"; exit 0; }
    [ "$(date +%s)" -ge "$end" ] && { echo "$left not DONE 0 after 25 s"; exit 1; }
    sleep 0.5
done
