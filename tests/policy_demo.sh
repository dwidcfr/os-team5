#!/usr/bin/env bash
# tests/policy_demo.sh — a trace that proves the policy does what we claim.
#
#   bash tests/policy_demo.sh
#
# One worker with K = 1, so jobs leave the queue strictly one at a time and
# the order of "sent to worker" lines in the server log IS the policy's order.
# Each part first occupies the worker with a "blocker" job, then queues jobs
# behind it, and prints the order in which they were dispatched.
#
#   Part 1  priority beats arrival order: a later priority-9 job goes first.
#   Part 2  aging beats priority: a priority-0 job that has waited 11 s
#           (effective priority 2) goes before a fresh priority-1 job.
#   Part 3  kill -USR1 switches the running server to FIFO: arrival order wins.
#
# The full server log is kept in tests/logs/policy.log for the report.

set -u
cd "$(dirname "$0")/.."
PORT=5001
C="./client 127.0.0.1 $PORT"
LOG=tests/logs/policy.log
mkdir -p tests/logs

make -s
rm -rf jobs.log out              # a fresh table: no jobs left from other runs
./server $PORT >"$LOG" 2>&1 & SRV=$!
sleep 0.3
./worker 127.0.0.1 $PORT 1 >/dev/null 2>&1 & WRK=$!
sleep 0.3
trap 'kill -TERM $WRK $SRV 2>/dev/null; wait 2>/dev/null' EXIT

# Print the dispatch order of the given ids, as the server logged it.
order() {
    grep -oE "job T5-[0-9]+ sent to worker [0-9]+ \(priority [0-9], effective [0-9]\)" "$LOG" \
        | grep -wE "$(echo "$@" | tr ' ' '|')" | sed 's/^job //; s/ sent to worker [0-9]*//'
}

echo "== Part 1: priority beats arrival order"
$C submit "sleep 3" 10 >/dev/null                 # blocker
low=$($C submit "echo low" 10 0)
high=$($C submit "echo high" 10 9)
echo "   queued: $low (priority 0), then $high (priority 9)"
sleep 4
order "$low" "$high" | sed 's/^/   dispatched: /'

echo
echo "== Part 2: aging beats priority (aging: +1 every 5 s)"
$C submit "sleep 11" 20 >/dev/null                # blocker
old=$($C submit "echo old" 10 0)
sleep 10
new=$($C submit "echo new" 10 1)
echo "   queued: $old (priority 0) at t=0, $new (priority 1) at t=10"
sleep 2.5
order "$old" "$new" | sed 's/^/   dispatched: /'
grep -E "job $old aged" "$LOG" | sed 's/^/   /'

echo
echo "== Part 3: kill -USR1 switches to FIFO while the server runs"
kill -USR1 "$SRV"
sleep 0.4
$C submit "sleep 3" 10 >/dev/null                 # blocker
a=$($C submit "echo first" 10 0)
b=$($C submit "echo second" 10 9)
echo "   queued: $a (priority 0), then $b (priority 9)"
sleep 4
grep "policy switched" "$LOG" | sed 's/^/   /'
order "$a" "$b" | sed 's/^/   dispatched: /'
