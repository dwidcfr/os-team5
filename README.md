# Team 5 — job runner

SOC 3010 Operating Systems, Inha University in Tashkent, Fall 2026 — term project.

A small job runner: a `client` submits shell commands, a `server` queues them and
decides which runs next and where, and a `worker` on another machine runs them,
captures their output, enforces their timeout and reports how they ended.

## Team

**Team number:** 5
**Team leader:** Odilov Muhammad Farrux (U2410176)

| Component               | Owner                  | ID       |
|-------------------------|------------------------|----------|
| Protocol and client     | Mominov Abdumalik      | U2410144 |
| Scheduler and policy    | Maxmudov Azizmurod     | U2410135 |
| Worker and limits       | Zotov Boris            | U2410297 |
| Durability and recovery | Odilov Muhammad Farrux | U2410176 |
| Operations and report   | Muhammadsafoyev Isroil | U2410145 |

## Build

```
make            # produces ./server ./worker ./client in this directory
make clean
```

Needs only `build-essential` on Ubuntu 22.04 or 24.04.

## Run

```
./server <port> [priority|fifo]             # default policy: priority with aging
./worker <server-host> <server-port> [K]    # default K = 1
./client <server-host> <server-port> submit "<command>" <timeout> [priority]
./client <server-host> <server-port> status <id>
./client <server-host> <server-port> cancel <id>
./client <server-host> <server-port> fetch  <id>
```

`kill -USR1 <server pid>` switches the running server between the two policies.

## Part 2: nothing accepted is lost

The server keeps a journal, `jobs.log`, in the directory it is started from.
Every change of a job is written there first (and `fsync`'d by `journal.h`),
then made, then answered. Each finished job's output is saved in `out/<id>`
before the job is journalled as finished. When the server starts it replays
`jobs.log`: finished jobs keep their result and output, queued jobs stay
queued, jobs that were running go back to the queue and run again, and new ids
continue after the old ones. Delete `jobs.log` (and `out/`) to start empty.

```
SUBMIT T5-7 10 0 1796529087 sort big.txt     id timeout priority time command
STATE  T5-7 DONE 0 1796529090                id state code time
```

## Policy

**Priority with aging.** Priority is 0–9; 9 is the highest, the default 0 is the
lowest, so a job that says nothing never jumps the queue. The highest effective
priority runs first, the oldest among equals. Every 5 seconds a waiting job gains
one level, up to 9, so no job waits forever behind a stream of urgent ones. With
every job at priority 0 this is exactly FIFO.

## Tests

```
bash tests/run_54.sh          # rows 1-12 of Details 1 §5.4 and row 13 of Details 2, on 127.0.0.1:5000
bash tests/policy_demo.sh     # a trace proving the policy, for the report
bash tests/eight_clients.sh [host] [port]
gcc -Wall -Isrc -o /tmp/jc tests/journal_check.c src/job.c && /tmp/jc   # replay, torn line, ids
```

## Layout

```
src/net.h        networking helpers from Homework 2, unchanged
src/proto.h      team number, sizes, job states, framing helpers
src/journal.h    the journal helpers from Details 2, unchanged
src/job.[ch]     the job table, the one function that changes a state, the journal
src/server.c     the server
src/worker.c     the worker
src/client.c     the client
docs/PROTOCOL.md the wire format
docs/COMPONENTS.md what each owner explains at the fair, and where in the code
docs/report.md   the source of report.pdf
tests/           test and demo scripts; their logs go to tests/logs/
```
