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

## Policy

**Priority with aging.** Priority is 0–9; 9 is the highest, the default 0 is the
lowest, so a job that says nothing never jumps the queue. The highest effective
priority runs first, the oldest among equals. Every 5 seconds a waiting job gains
one level, up to 9, so no job waits forever behind a stream of urgent ones. With
every job at priority 0 this is exactly FIFO.

## Tests

```
bash tests/run_54.sh          # the twelve rows of §5.4, on 127.0.0.1:5000
bash tests/policy_demo.sh     # a trace proving the policy, for the report
bash tests/eight_clients.sh [host] [port]
gcc -Wall -Isrc -o /tmp/jlc tests/job_line_check.c src/job.c && /tmp/jlc
```

## Layout

```
src/net.h        networking helpers from Homework 2, unchanged
src/proto.h      team number, sizes, job states, framing helpers
src/job.[ch]     the job table and the one function that changes a state
src/server.c     the server
src/worker.c     the worker
src/client.c     the client
docs/PROTOCOL.md the wire format
tests/           test and demo scripts; their logs go to tests/logs/
```
