#!/usr/bin/env bash
# tests/run_54.sh — the twelve rows of Details 1 §5.4 and row 13 of Details 2
# §4, run the way the assistant's script runs them: everything on one machine
# over 127.0.0.1:5000, commands exactly as written in the table. One PASS/FAIL
# line per row; exit code = number of FAILs.
#
# The server keeps jobs.log and out/ in the directory it starts in (the root of
# the repository); the run starts by deleting both, so it starts from nothing.
#
#   bash tests/run_54.sh
#
# The logs of the run are kept in tests/logs/ for the report.

set -u
cd "$(dirname "$0")/.."

PORT=5000
C="./client 127.0.0.1 $PORT"
LOGS=tests/logs
mkdir -p "$LOGS"
rm -f "$LOGS"/*.log

pass=0
fail=0
ok()  { echo "PASS  row $1  $2"; pass=$((pass + 1)); }
bad() { echo "FAIL  row $1  $2"; fail=$((fail + 1)); }

SRV=""
WRK=""
cleanup() {
    [ -n "$WRK" ] && kill -TERM "$WRK" 2>/dev/null
    [ -n "$SRV" ] && kill -TERM "$SRV" 2>/dev/null
    wait 2>/dev/null
}
trap cleanup EXIT

# First line of the client's standard output — what the script compares.
first() { "$@" 2>/dev/null | head -n 1; }

# Wait (up to $2 seconds) until `status $1` prints a final state; echo it.
wait_final() {
    local id=$1 limit=$2 s
    local end=$(( $(date +%s) + limit ))
    while :; do
        s=$(first $C status "$id")
        case "$s" in
            *QUEUED|*RUNNING|"") ;;
            *) echo "$s"; return 0 ;;
        esac
        [ "$(date +%s)" -ge "$end" ] && { echo "$s"; return 1; }
        sleep 0.2
    done
}

if ss -ltn 2>/dev/null | grep -q ":$PORT "; then
    echo "port $PORT is busy — stop whatever is using it first"
    exit 99
fi

rm -rf jobs.log out

# ---------------------------------------------------------------------------
# 1. make; ./server 5000 &; ./worker 127.0.0.1 5000 1 &
# ---------------------------------------------------------------------------
make >"$LOGS/make.log" 2>&1
./server $PORT >"$LOGS/server.log" 2>&1 & SRV=$!
sleep 0.5
./worker 127.0.0.1 $PORT 1 >"$LOGS/worker.log" 2>&1 & WRK=$!
sleep 0.5
if [ -x server ] && [ -x worker ] && [ -x client ] \
   && grep -qx "server: listening on port $PORT" "$LOGS/server.log" \
   && grep -qx "worker: connected to 127.0.0.1:$PORT, K=1" "$LOGS/worker.log"; then
    ok 1 "three executables; both start lines printed"
else
    bad 1 "build or start lines"
fi

# ---------------------------------------------------------------------------
# 2. submit "echo hello" 10 -> id; 2 s later status; fetch
# ---------------------------------------------------------------------------
id=$(first $C submit "echo hello" 10)
sleep 2
st=$(first $C status "$id")
out=$($C fetch "$id")
if [[ "$id" =~ ^T5-[0-9]+$ ]] && [ "$st" = "$id DONE 0" ] && [ "$out" = "hello" ]; then
    ok 2 "$id; $st; $out"
else
    bad 2 "id='$id' status='$st' fetch='$out'"
fi

# ---------------------------------------------------------------------------
# 3. submit "exit 3" 10; submit "ls /nonexistent" 10; status and fetch of both
# ---------------------------------------------------------------------------
a=$(first $C submit "exit 3" 10)
b=$(first $C submit "ls /nonexistent" 10)
sa=$(wait_final "$a" 4)
sb=$(wait_final "$b" 4)
fb=$($C fetch "$b")
if [ "$sa" = "$a DONE 3" ] && [ "$sb" = "$b DONE 2" ] && [[ "$fb" == *"No such file"* ]]; then
    ok 3 "DONE 3; DONE 2; output has 'No such file'"
else
    bad 3 "a='$sa' b='$sb' fetch='$fb'"
fi

# ---------------------------------------------------------------------------
# 4. submit "sleep 100" 2; 4 s later status; then pgrep -xf "sleep 100"
# ---------------------------------------------------------------------------
id=$(first $C submit "sleep 100" 2)
sleep 4
st=$(first $C status "$id")
if [ "$st" = "$id KILLED TIMEOUT" ] && ! pgrep -xf "sleep 100" >/dev/null; then
    ok 4 "KILLED TIMEOUT; pgrep finds nothing"
else
    bad 4 "status='$st' pgrep='$(pgrep -xf 'sleep 100' | tr '\n' ' ')'"
fi

# ---------------------------------------------------------------------------
# 5. submit "sleep 30" 60; 1 s later status; cancel; status; pgrep -xf "sleep 30"
# ---------------------------------------------------------------------------
id=$(first $C submit "sleep 30" 60)
sleep 1
s1=$(first $C status "$id")
s2=$(first $C cancel "$id")
s3=$(first $C status "$id")
if [ "$s1" = "$id RUNNING" ] && [ "$s2" = "$id CANCELLED" ] \
   && [ "$s3" = "$id CANCELLED" ] && ! pgrep -xf "sleep 30" >/dev/null; then
    ok 5 "RUNNING; CANCELLED; CANCELLED; nothing running"
else
    bad 5 "'$s1' '$s2' '$s3' pgrep='$(pgrep -xf 'sleep 30' | tr '\n' ' ')'"
fi

# ---------------------------------------------------------------------------
# 6. K = 1: three "sleep 3" back to back; pgrep -xfc "sleep 3" every 0.5 s
# ---------------------------------------------------------------------------
j1=$(first $C submit "sleep 3" 10)
j2=$(first $C submit "sleep 3" 10)
j3=$(first $C submit "sleep 3" 10)
max=0
end=$(( $(date +%s) + 12 ))
done3=0
while [ "$(date +%s)" -lt "$end" ]; do
    n=$(pgrep -xfc "sleep 3")
    [ "$n" -gt "$max" ] && max=$n
    d=0
    for j in "$j1" "$j2" "$j3"; do
        [ "$(first $C status "$j")" = "$j DONE 0" ] && d=$((d + 1))
    done
    [ "$d" -eq 3 ] && { done3=1; break; }
    sleep 0.5
done
if [ "$max" -le 1 ] && [ "$done3" -eq 1 ]; then
    ok 6 "count never above 1; all three DONE 0 within 12 s"
else
    bad 6 "max running=$max, all done=$done3"
fi

# ---------------------------------------------------------------------------
# 7. Eight clients started in the same second, each submit "sleep 2" 10
# ---------------------------------------------------------------------------
T=$(mktemp -d)
t0=$(date +%s.%N)
pids=()
for i in 1 2 3 4 5 6 7 8; do
    ( $C submit "sleep 2" 10 | head -n 1 >"$T/$i" ) &
    pids+=($!)
done
wait "${pids[@]}"
t1=$(date +%s.%N)
took=$(echo "$t1 - $t0" | bc)
ids=$(cat "$T"/* | sort -u)
nids=$(echo "$ids" | grep -c '^T5-')
all=1
for j in $ids; do
    [ "$(wait_final "$j" 25)" = "$j DONE 0" ] || all=0
done
rm -rf "$T"
if [ "$nids" -eq 8 ] && (( $(echo "$took < 4" | bc) )) && [ "$all" -eq 1 ]; then
    ok 7 "eight different ids in $(printf %.2f "$took") s; all eight DONE 0"
else
    bad 7 "ids=$nids in $took s, all done=$all"
fi

# ---------------------------------------------------------------------------
# 8. nc connects and types nothing; meanwhile submit "echo x" 10
# ---------------------------------------------------------------------------
( sleep 10 | nc 127.0.0.1 $PORT >/dev/null 2>&1 ) &
NC=$!
sleep 0.5
id=$(timeout 4 $C submit "echo x" 10 2>/dev/null | head -n 1)
kill "$NC" 2>/dev/null; pkill -f "nc 127.0.0.1 $PORT" 2>/dev/null
if [[ "$id" =~ ^T5-[0-9]+$ ]]; then
    ok 8 "submit got $id while nc sat silent"
else
    bad 8 "no id while nc was connected"
fi

# ---------------------------------------------------------------------------
# 9. status T5-99999
# ---------------------------------------------------------------------------
st=$(first $C status T5-99999)
$C status T5-99999 >/dev/null 2>&1
rc=$?
if [ "$st" = "T5-99999 UNKNOWN" ] && [ "$rc" -eq 2 ]; then
    ok 9 "T5-99999 UNKNOWN, exit code 2"
else
    bad 9 "'$st' exit $rc"
fi

# ---------------------------------------------------------------------------
# 10. ps -o pid,ppid,stat,comm --ppid <worker pid> after all of the above
# ---------------------------------------------------------------------------
sleep 0.5
zombies=$(ps -o pid,ppid,stat,comm --ppid "$WRK" --no-headers | awk '$3 ~ /Z/' | wc -l)
if [ "$zombies" -eq 0 ]; then
    ok 10 "no process in state Z under the worker"
else
    bad 10 "$zombies zombie(s)"
fi

# ---------------------------------------------------------------------------
# 11. ls /proc/<pid>/fd | wc -l for server and worker, before and after
#     100 "echo hi" jobs
# ---------------------------------------------------------------------------
sfd0=$(ls /proc/"$SRV"/fd | wc -l)
wfd0=$(ls /proc/"$WRK"/fd | wc -l)
last=""
for i in $(seq 1 100); do
    last=$(first $C submit "echo hi" 10)
done
wait_final "$last" 30 >/dev/null
sleep 0.5
sfd1=$(ls /proc/"$SRV"/fd | wc -l)
wfd1=$(ls /proc/"$WRK"/fd | wc -l)
if [ "$sfd0" -eq "$sfd1" ] && [ "$wfd0" -eq "$wfd1" ]; then
    ok 11 "server $sfd0 -> $sfd1, worker $wfd0 -> $wfd1"
else
    bad 11 "server $sfd0 -> $sfd1, worker $wfd0 -> $wfd1"
fi

# ---------------------------------------------------------------------------
# 12. submit "sleep 30" 60; 1 s later kill -TERM <worker>; 2 s later status
#     and pgrep -xf "sleep 30"; then kill -TERM <server> and ./server 5000
#     again at once
# ---------------------------------------------------------------------------
id=$(first $C submit "sleep 30" 60)
sleep 1
kill -TERM "$WRK"
sleep 2
st=$(first $C status "$id")
left=$(pgrep -xf "sleep 30" | wc -l)
wgone=0; kill -0 "$WRK" 2>/dev/null || wgone=1
wait "$WRK" 2>/dev/null
WRK=""

kill -TERM "$SRV"
sgone=0
for i in $(seq 1 20); do                      # up to 2 s
    kill -0 "$SRV" 2>/dev/null || { sgone=1; break; }
    sleep 0.1
done
wait "$SRV" 2>/dev/null
SRV=""
./server $PORT >"$LOGS/server2.log" 2>&1 & SRV=$!
sleep 0.5
restarted=0
grep -qx "server: listening on port $PORT" "$LOGS/server2.log" \
    && ! grep -q "Address already in use" "$LOGS/server2.log" && restarted=1

if [ "$st" = "$id KILLED SIGNAL 9" ] && [ "$left" -eq 0 ] && [ "$wgone" -eq 1 ] \
   && [ "$sgone" -eq 1 ] && [ "$restarted" -eq 1 ]; then
    ok 12 "KILLED SIGNAL 9; nothing running; worker gone; server exits and restarts at once"
else
    bad 12 "status='$st' left=$left worker_gone=$wgone server_gone=$sgone restarted=$restarted"
fi

# ---------------------------------------------------------------------------
# 13. Delete jobs.log; ./server 5000 &; ./worker 127.0.0.1 5000 1 &.
#     $C submit "echo a" 10 -> A; 2 s later $C submit "sleep 4" 20 -> B and
#     $C submit "echo c" 10 -> C; 1 s later kill -9 <server pid> and
#     kill -TERM <worker pid>; when both have exited, ./server 5000 & and then
#     ./worker 127.0.0.1 5000 1 &; 12 s later status of A, B and C; fetch of A
#     and of C; $C submit "echo d" 10 -> D
# Expected: A DONE 0 · B DONE 0 · C DONE 0; a; c; D differs from A, B and C
# ---------------------------------------------------------------------------
kill -TERM "$SRV" 2>/dev/null; wait "$SRV" 2>/dev/null; SRV=""

rm -f jobs.log
./server $PORT >"$LOGS/server13a.log" 2>&1 & SRV=$!
sleep 0.5
./worker 127.0.0.1 $PORT 1 >"$LOGS/worker13a.log" 2>&1 & WRK=$!
sleep 0.5
A=$(first $C submit "echo a" 10)
sleep 2
B=$(first $C submit "sleep 4" 20)
Cj=$(first $C submit "echo c" 10)
sleep 1
kill -9 "$SRV"
kill -TERM "$WRK" 2>/dev/null          # it may already have left with the server
wait "$SRV" "$WRK" 2>/dev/null
SRV=""; WRK=""
cp jobs.log "$LOGS/jobs13-at-crash.log" 2>/dev/null

./server $PORT >"$LOGS/server13b.log" 2>&1 & SRV=$!
sleep 0.5
./worker 127.0.0.1 $PORT 1 >"$LOGS/worker13b.log" 2>&1 & WRK=$!
sleep 12
sA=$(first $C status "$A")
sB=$(first $C status "$B")
sC=$(first $C status "$Cj")
fA=$(first $C fetch "$A")
fC=$(first $C fetch "$Cj")
D=$(first $C submit "echo d" 10)
cp jobs.log "$LOGS/jobs13-after.log" 2>/dev/null

if [ "$sA" = "$A DONE 0" ] && [ "$sB" = "$B DONE 0" ] && [ "$sC" = "$Cj DONE 0" ] \
   && [ "$fA" = "a" ] && [ "$fC" = "c" ] && [[ "$D" =~ ^T5-[0-9]+$ ]] \
   && [ "$D" != "$A" ] && [ "$D" != "$B" ] && [ "$D" != "$Cj" ]; then
    ok 13 "$sA · $sB · $sC; $fA; $fC; $D is new"
else
    bad 13 "A='$sA' B='$sB' C='$sC' fetchA='$fA' fetchC='$fC' D='$D'"
fi

echo "----"
echo "$pass passed, $fail failed"
exit "$fail"
