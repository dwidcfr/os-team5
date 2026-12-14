---
title: "Team 5 — Job Runner"
subtitle: "SOC 3010 Operating Systems, Inha University in Tashkent, Fall 2026 — Term Project Report"
geometry: margin=1.7cm
fontsize: 10pt
colorlinks: true
---

# 1. Design in one diagram

```
   machine A (server)                                    machine B (worker)
 +------------------------------------------+         +------------------------------+
 |  ./server 5000                           |  TCP    |  ./worker <A's ip> 5000 K    |
 |  one process, one poll() loop            |<--------|  connects OUT to the server  |
 |                                          | HELLO K |                              |
 |  job table (memory, job.c)               | RUN ->  |  per job: fork()             |
 |    every change: 1. journal_append       | CANCEL->|    child: setpgid, pipe,     |
 |                  2. job_apply            | <-REPORT|           exec /bin/sh -c    |
 |                  3. answer               |         |    parent: timer, poll pipe, |
 |  ./jobs.log   journal, fsync per line    |         |            waitpid, report   |
 |  ./out/T5-n   output of each job         |         |  SIGCHLD reaper, SIGTERM:    |
 |  scheduler: priority with aging          |         |    kill groups, reap, report |
 +------------------------------------------+         +------------------------------+
        ^  TCP, one request + one answer per connection
        |
   ./client <A's ip> 5000 submit|status|cancel|fetch ...    (any machine)
```

Three C programs. The **server** is one process: a single `poll()` loop serves
the listening socket, every client and every worker, so the job table is plain
memory with no locks. The **worker** runs on another machine, connects to the
server (the server needs no list of workers), runs each job through
`/bin/sh -c` in its own process group, captures stdout and stderr through a
pipe, enforces the timeout and reports how the job ended. The **client** makes
one request, prints one line and exits. The job table lives in the server's
memory; its journal `jobs.log` and the output files `out/<id>` live in the
directory the server was started from.

# 2. The protocol

One message is one line ending in `\n`, read in a loop. A payload (a job's
output) is length-prefixed: the line says how many raw bytes follow. The command
is always the rest of the line and is never split into words.

| Message | Fields | Sent by | Answer |
|---|---|---|---|
| `SUBMIT` | timeout (s, >=1), priority 0-9, command | client | `ID <id>` or `ERR <reason>` |
| `STATUS` | id | client | `STATE <id> <state>` or `UNKNOWN <id>` |
| `CANCEL` | id | client | `CANCELLED <id>`, `ALREADY_FINISHED <id>` or `UNKNOWN <id>` |
| `FETCH` | id | client | `OUTPUT <n>` + n raw bytes, `NOTFINISHED <id>` or `UNKNOWN <id>` |
| `HELLO` | K | worker, first line | none; the server records K free slots |
| `RUN` | id, timeout, command | server to worker | later a `REPORT` |
| `CANCEL` | id | server to worker | later a `REPORT ... CANCELLED` |
| `REPORT` | id, state, code/signal, n + n raw bytes | worker | none; the slot is free again |
| `GOODBYE` | — | worker on SIGTERM | the server closes the connection |

States: `QUEUED`, `RUNNING`, `DONE <code>`, `KILLED TIMEOUT`,
`KILLED SIGNAL <n>`, `CANCELLED`. **How the answer to `fetch` ends:** it does
not need an end marker — `OUTPUT <n>` says exactly how many bytes follow, so
output with many lines or with no final newline arrives byte for byte. The
server closes every client connection after its one answer.

# 3. The policy and a trace that proves it

**Priority with aging.** The QUEUED job with the highest effective priority runs
next (9 is the highest, the default 0 the lowest), the oldest among equals, so
with all jobs at 0 it is FIFO. A waiting job gains one level every 5 seconds, up
to 9, so a low-priority job cannot starve behind a stream of urgent ones;
`kill -USR1 <server>` switches to plain FIFO while the server runs.

Trace from `tests/policy_demo.sh` (one worker, K = 1, so the order of
"sent to worker" is the policy's order); lines copied from the server's own log,
`tests/logs/policy.log`:

```
job T5-1 sent to worker 1 (priority 0, effective 0)        <- blocker, "sleep 3"
job T5-2 accepted: "echo low" timeout 10 priority 0
job T5-3 accepted: "echo high" timeout 10 priority 9
job T5-3 sent to worker 1 (priority 9, effective 9)        <- later but higher: first
job T5-2 sent to worker 1 (priority 0, effective 0)
job T5-4 sent to worker 1 (priority 0, effective 0)        <- blocker, "sleep 11"
job T5-5 accepted: "echo old" timeout 10 priority 0
job T5-5 aged to priority 1
job T5-5 aged to priority 2                                <- 10 s of waiting
job T5-6 accepted: "echo new" timeout 10 priority 1
job T5-5 sent to worker 1 (priority 0, effective 2)        <- aging beats priority 1
job T5-6 sent to worker 1 (priority 1, effective 1)
server: policy switched to fifo                            <- kill -USR1
job T5-8 accepted: "echo first" timeout 10 priority 0
job T5-9 accepted: "echo second" timeout 10 priority 9
job T5-8 sent to worker 1 (priority 0, effective 0)        <- FIFO: arrival order wins
job T5-9 sent to worker 1 (priority 9, effective 9)
```

# 4. Part 2: the journal

**Line format** (`src/job.c`; the time keeps queue order and aging across a restart):

```
SUBMIT <id> <timeout> <priority> <time> <command...>     SUBMIT T5-2 20 0 1796529089 sleep 4
STATE  <id> <STATE> <code> <time>                        STATE T5-2 RUNNING 0 1796529089
```

**Write first, then answer.** `job_new()` appends `SUBMIT` with
`journal_append()` (which `fsync`s), then calls `job_apply()` with the same line;
only then does the server send `ID`. If the line cannot be written, the client
gets `ERR` and no id. Every change of state goes through `job_set_state()`,
which does the same with a `STATE` line. Before a job is journalled as finished,
its output is written to `out/<id>.tmp`, `fsync`'d and renamed to `out/<id>`.

**At restart, in order:** (1) read `jobs.log` from the top with `journal_next()`
and call `job_apply()` alone on every line — it never writes the journal, and
skips a line it does not understand; no `jobs.log` means an empty table;
(2) `journal_open()` for appending, which cuts off a torn last line;
(3) every job still `RUNNING` goes back to `QUEUED` through `job_set_state()`,
so that change is journalled too; (4) ids continue after the highest one
replayed; (5) only then does the poll loop accept anybody. Row 13, from our run
(`tests/logs/`): the journal at the moment of `kill -9`, then the new server:

```
SUBMIT T5-1 10 0 1796529087 echo a         | server: journal jobs.log: 6 line(s) replayed,
STATE T5-1 RUNNING 0 1796529087            |         0 skipped, 3 job(s), next id T5-4
STATE T5-1 DONE 0 1796529087               | job T5-2 requeued: it was running when the
SUBMIT T5-2 20 0 1796529089 sleep 4        |   server stopped
STATE T5-2 RUNNING 0 1796529089            | job T5-2 -> QUEUED
SUBMIT T5-3 10 0 1796529089 echo c         | ... T5-3 -> DONE 0 ... T5-2 -> DONE 0
                                           | job T5-4 accepted: "echo d"
```

**A command that must not run twice:** `echo paid >> ledger.txt`. A job that was
`RUNNING` at the crash runs again from the start, so the line would be appended
twice and the payment counted twice. (Likewise `mv a.txt b.txt` succeeds the
first time and fails with exit code 1 the second.) **fsync:** `write` only hands
the bytes to the OS; `kill -9` ends the server, not the OS, so they still reach
the disk, but after a power cut only lines that were `fsync`'d survive.

# 5. One real failure

**What went wrong.** Once the journal was in, the policy trace of section 3
stopped proving anything. When a run of `tests/policy_demo.sh` had been stopped
half way (Ctrl+C), the next run printed one dispatch line too few:

```
== Part 1: priority beats arrival order
   queued: T5-5 (priority 0), then T5-6 (priority 9)
   dispatched: T5-6 (priority 9, effective 9)
                                        <- T5-5 missing
```

The ids already gave it away: Part 1 should queue T5-2 and T5-3, not T5-5 and
T5-6. The original logs were not kept, so for this report we removed the fix
again and reproduced the failure (14 December). These are the first lines of
the second run's server log, `tests/logs/failure-stale-journal.log`:

```
server: journal jobs.log: 4 line(s) replayed, 0 skipped, 3 job(s), next id T5-4
job T5-1 requeued: it was running when the server stopped
job T5-3 sent to worker 1 (priority 9, effective 9)     <- jobs of the old run
job T5-2 sent to worker 1 (priority 0, effective 0)
job T5-1 sent to worker 1 (priority 0, effective 0)     <- old "sleep 3"
job T5-4 accepted: "sleep 3" timeout 10 priority 0      <- this run starts here
job T5-5 accepted: "echo low" timeout 10 priority 0
job T5-6 accepted: "echo high" timeout 10 priority 9
```

**How we found the cause.** The `replayed` line at the top: the demo starts its
server in the root of the repository, where `jobs.log` from the interrupted run
was still lying. The server did exactly what Part 2 demands, no accepted job is
lost, and ran the three old jobs first. The old `sleep 3` held the only slot
(K = 1) for the first seconds of the new run, so T5-5 had not been dispatched
yet when the script read the log. Even an uninterrupted second run was wrong in
a smaller way: its ids started at T5-10 and no longer matched this report.

**What we changed.** The demo starts from an empty table: `rm -rf jobs.log out`
before it starts the server (commit `9d986b7`, `tests/policy_demo.sh`; `tests/run_54.sh`
does the same at its start). With the same stale `jobs.log` in place,
the fixed script logs `0 line(s) replayed ... next id T5-1` and prints the
trace of section 3 again. The lesson: once the server keeps state on disk, a
test must decide which state it starts from.

# 6. Who owns what

Team 5, team leader: **Odilov Muhammad Farrux** (U2410176). Same table as `README.md`.

| Component | Owner | ID |
|---|---|---|
| Protocol and client | Mominov Abdumalik | U2410144 |
| Scheduler and policy | Maxmudov Azizmurod | U2410135 |
| Worker and limits | Zotov Boris | U2410297 |
| Durability and recovery | Odilov Muhammad Farrux | U2410176 |
| Operations and report (also testing and load) | Muhammadsafoyev Isroil | U2410145 |
