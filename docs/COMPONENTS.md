# Components — what each owner must be able to explain and change live

At the fair the examiner picks members and asks about **their own** component,
at the code. The grade is what you can explain and change live; a component
whose owner cannot explain it scores zero for that member. This file walks
through each component, the examiner's published question, and where exactly in
the code the answer is.

Read your section, then do its "change it live" exercise yourself and watch what
breaks. That is the preparation.

Functions are named rather than line numbers, because line numbers move.

---

## 1. Protocol and client

**Yours:** `docs/PROTOCOL.md`, `src/proto.h`, `src/client.c`, and the server's
reading loop — `on_readable()` and `process()` in `src/server.c`.

**How it works.** Every message is one line ending in `\n`. The only exception
is a payload (a job's output): `OUTPUT <n>` or `REPORT ... <n>` says how many raw
bytes follow, because output may be many lines and may not end in a newline. The
command is always the tail of a `SUBMIT` / `RUN` line and is never split into
words — `rest_after()` in `proto.h` skips the fixed fields and keeps the rest.

The client builds its request, connects, sends one line, reads one line with
`read_line()` from `net.h`, prints exactly what the contract says on the first
line, and exits with the contract's code.

**The question:** *"A client dies half way through a submit. Where does your
read loop handle that?"*

In `server.c`:
- `on_readable()` does **one** `read()` per `poll()` readiness, so it never
  blocks waiting for the rest of a line.
- The bytes go into that connection's own buffer, `c->in`. `process()` only acts
  on **whole** lines (`memchr(c->in, '\n', ...)`); half a `SUBMIT` just sits there.
- When the client dies, the next `read()` returns 0 and `close_conn()` drops the
  connection together with its half line. No job was created, because no job is
  created until the `\n` arrives.

Try it: `printf 'SUBMIT 10 0 echo hi' | nc 127.0.0.1 5000` (no newline) — the
server logs nothing about a job.

**Likely follow-ups**
- *Why can't the client use `client_connect()` from `net.h`?* It exits with code 1
  on failure; the contract demands code 3 and the exact message
  `client: cannot connect to <host>:<port>`. See `connect_or_fail()`.
- *Why is `read_line()` safe before a payload?* It reads one byte at a time and
  stops at `\n`, so it can never swallow the first byte of the output after it.
- *Why must the first line be exact?* The assistant's script compares it; extra
  words on it fail the row.

**Change it live:** add a verb `list` that prints every job's id and state.
You touch `client.c` (accept the verb, build `LIST`), `client_line()` in
`server.c` (answer it), and `PROTOCOL.md`.

---

## 2. Scheduler and policy

**Yours:** in `src/server.c` — `policy_next()`, `pick()`, `older()`, `age()`,
`age_tick()`, `maybe_switch_policy()`, `free_worker()`, `dispatch()`, and the
constant `AGING_SECS`. The trace: `tests/policy_demo.sh`.

**How it works.** After every event the main loop calls `dispatch()`: while some
worker has a free slot (`free_worker()`) and some job is `QUEUED`,
`policy_next()` picks one and `RUN` is sent. A slot is taken when `RUN` goes out
and given back only when that job's `REPORT` arrives (`finish_report()`), so a
worker never runs more than its K.

`pick()` is the policy: the highest `eff_priority` wins; among equals, the one
queued earliest (`older()`). With every job at the default 0 that is FIFO.

**The question:** *"Switch to priority now. What starves, and what stops it?"*

- Switch: `kill -USR1 <server pid>` → `maybe_switch_policy()` flips between
  FIFO and priority while the server runs; the queue is untouched.
- What starves: under plain priority, a priority-0 job waits forever if
  higher-priority jobs keep arriving.
- What stops it: `age()`. Every `AGING_SECS` (5 s) of waiting adds one level, up
  to 9. At 9 it ties with any newcomer, and `older()` breaks the tie in its
  favour. So nothing waits more than about 9 × 5 = 45 s beyond its turn.

**The trace for the report:** `bash tests/policy_demo.sh` prints three parts —
priority beating arrival order, aging beating priority (a job aged to 2 goes
before a fresh 1), and the live switch to FIFO. The server's full log of that
run is `tests/logs/policy.log`; every line in it is printed by the server itself.

**Change it live:** make aging faster (`AGING_SECS 1`) and rerun Part 2; or turn
the policy into shortest-job-first by comparing `timeout` in `pick()`.

---

## 3. Worker and limits

**Yours:** `src/worker.c` — `run_job()`, `kill_job()`, `check_timeouts()`,
`reap()`, `drain()`, `verdict()`, `report_finished()`, `shut_down()`.

**How it works.** `run_job()` is the only place that calls `fork()`. The child
puts itself in its own process group (`setpgid(0, 0)`), points stdin at
`/dev/null`, sends **both** stdout and stderr into the pipe, and execs
`/bin/sh -c <command>`. The parent keeps the pipe's read end and the deadline.
The main loop `poll()`s the server socket, the self-pipe and every job's pipe;
its timeout is the time to the nearest deadline.

**The question:** *"Which line turns a timeout kill into KILLED, not DONE 0?"*

`kill_job()`:
```c
s->reason = why;                    /* <- BEFORE the kill */
kill(-s->pgid, SIGKILL);            /* negative pid: the whole group */
```
`waitpid()` only says "killed by signal 9" — it cannot tell a timeout from a
cancel from somebody else's kill. So the worker writes down *why* before it
kills, and `verdict()` turns `R_TIMEOUT` into `KILLED_TIMEOUT`, `R_CANCEL` into
`CANCELLED`, and an unexplained signal into `KILLED_SIGNAL <n>`.

`verdict()` checks `WIFEXITED` **first**: a job that exited on its own a moment
before the timer fired is honestly `DONE`, not `KILLED`.

**Likely follow-ups**
- *Why `kill(-pgid)`?* `sh -c "sleep 100"` can be two processes; killing only the
  shell leaves `sleep` alive. The negative pid signals the whole group.
- *Why `setpgid` in both parent and child?* Whichever runs first wins; there is
  no moment in which the child exists outside its group.
- *Why `waitid(..., WNOWAIT)` in `reap()`?* It looks at an exited child without
  reaping it. While the shell is a zombie its pid — and so its group id — cannot
  be reused, so it is safe to kill what the shell left behind (`sleep 100 &`
  would otherwise hold the pipe open forever). Then `waitpid()` reaps it.
- *How do you know no zombies?* Every `SIGCHLD` pokes the self-pipe; `reap()`
  loops until nobody is left. Row 10 of the test checks with `ps`.
- *How do you know no descriptor leaks?* Pipes are created `O_CLOEXEC`, the
  parent closes the write end at once, the read end is closed at EOF, and the
  server socket is `FD_CLOEXEC` so jobs never inherit it. Row 11 counts
  `/proc/<pid>/fd` before and after 100 jobs.
- *Why is stderr in the pipe?* `ls /nonexistent` writes its error to stderr, and
  row 3 expects `fetch` to show it.
- *Why report only when reaped AND at EOF?* Otherwise the end of the output can
  arrive after the report and be lost.

**Change it live:** on timeout, send `SIGTERM` first and `SIGKILL` only after a
one-second grace period — `check_timeouts()` and `kill_job()`.

---

## 4. Durability and recovery

**Yours:** `src/job.c` / `job.h` (the table, `job_set_state()`, `job_to_line()`,
`job_from_line()`), and in `src/server.c` the `CANCEL` branch of
`client_line()`, `finish_report()`, `release_job()`, `close_conn()`.

**How it works.** Every job lives in one table, and `job_set_state()` is the
only function that assigns a state — `grep -rn -- '->state = ' src/` finds
exactly one line. It also logs every change, which is why the server's output is
a full trace. `job_to_line()` / `job_from_line()` turn a record into one line of
text and back (checked by `tests/job_line_check.c`); Phase 2 persistence plugs
straight into them.

**The question:** *"I cancel a running job. Which processes notice, and how?"*

1. The **client** sends `CANCEL <id>` and exits after the answer.
2. The **server** (`client_line()`): the job is `RUNNING`, so it sends
   `CANCEL <id>` to the worker that runs it, marks `cancel_sent`, calls
   `job_set_state(..., J_CANCELLED)` and answers `CANCELLED <id>`.
3. The **worker** (`server_line()` → `kill_job(s, R_CANCEL)`) records the reason
   and sends `SIGKILL` to the job's process group.
4. The **shell and everything it started** die.
5. The kernel sends the worker **`SIGCHLD`**; the handler pokes the self-pipe,
   `poll()` wakes, `reap()` collects the shell, `drain()` reads the pipe to EOF.
6. `report_finished()` sends `REPORT <id> CANCELLED`. The server's
   `finish_report()` gives the slot back; the state stays `CANCELLED`, because
   that is what the client was already told.

**What happens when a worker says goodbye.** On `SIGTERM` the worker kills,
reaps and reports its jobs as `KILLED SIGNAL 9`, then sends `GOODBYE`. If a
worker's connection simply drops, `close_conn()` calls `release_job()`, which
puts every job still `RUNNING` there back to `QUEUED`; it runs again on the next
free worker.

**Known Phase 1 limit — say it before you are asked.** If a worker is killed
with `SIGKILL` it cannot clean up, so its job keeps running on that machine and
also runs again elsewhere after the requeue. A vanishing worker is Phase 2's
subject; `prctl(PR_SET_PDEATHSIG)` in the child and a persistent job table are
the natural next steps.

**Change it live:** make the server write `job_to_line()` to a file on every
`job_set_state()`, and read the file back at start-up.

---

## 5. Operations and report

**Yours:** `Makefile`, `README.md`, `.gitignore`, the git history, the test
scripts in `tests/`, and the report (template in Details 2).

**The question:** *"Show me a fresh clone building, and where the trace in your
report came from."*

```
git clone <repository> team5 && cd team5
make
ls server worker client
bash tests/run_54.sh
```
The trace comes from `bash tests/policy_demo.sh`; the server's own log of that
run is `tests/logs/policy.log`. Every line in it is printed by the server — by
`job_set_state()`, `dispatch()` and `age()` — so it is the system describing
itself, not something written by hand.

**Likely follow-ups**
- *Why tabs in the Makefile?* `make` refuses recipe lines that start with spaces.
- *Why no folders called `server`, `worker`, `client`?* `gcc -o server` fails if
  a directory of that name already exists.
- *Why are the binaries not in git?* They are build output; `.gitignore` keeps
  them out so a fresh clone proves `make` works.

**Change it live:** add a `make test` target that runs `tests/run_54.sh`.

---

## Before the fair

- Server and at least one worker on **two physical laptops** — a one-laptop
  demo scores zero for the whole project. Practise with bridged networking.
- Start the server first, then `./worker <server-laptop-ip> <port> [K]` on the
  other laptop. Firewalls can stay closed on the worker side: the worker
  connects out to the server.
- The examiner may kill a worker mid-job, start eight clients at once
  (`tests/eight_clients.sh <ip> <port>`), or change K — that means restarting a
  worker with a different K; the server learns it from `HELLO`.
