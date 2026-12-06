# Protocol — team 5

One message is one line ending in `\n`. A line is read in a loop, because one
`write` is not one `read`. The only exception is a **payload** (the captured
output of a job): it may be many lines and may end without a newline, so it is
length-prefixed — the line says how many bytes follow, then exactly that many
raw bytes follow it.

Job ids are `T5-1`, `T5-2`, … The server issues them; nobody else invents one.

The command string is always **the rest of the line** and is never split into
words. The worker hands it to `/bin/sh -c` unchanged, so `exit 3`, pipes and
quotes behave exactly as they do in a terminal.

## Client to server

| Message | Meaning |
|---|---|
| `SUBMIT <timeout> <priority> <command...>` | queue a job; timeout in whole seconds, >= 1; priority 0-9, 0 is the default and the lowest |
| `STATUS <id>` | ask what happened to a job |
| `CANCEL <id>` | stop a job |
| `FETCH <id>` | ask for the job's captured output |

## Server to client

| Message | Sent for |
|---|---|
| `ID <id>` | a successful `SUBMIT` |
| `STATE <id> <state>` | `STATUS`; state is one of `QUEUED`, `RUNNING`, `DONE <code>`, `KILLED TIMEOUT`, `KILLED SIGNAL <n>`, `CANCELLED` |
| `CANCELLED <id>` | the job was queued or running and is now cancelled |
| `ALREADY_FINISHED <id>` | `CANCEL` arrived after the job had finished |
| `OUTPUT <nbytes>` + `<nbytes raw>` | `FETCH` of a finished job |
| `NOTFINISHED <id>` | `FETCH` of a job that has not finished |
| `UNKNOWN <id>` | any verb with an id this server never issued |

The server answers one request and closes the connection: the client makes one
request, prints one answer and exits.

The answers survive a server restart: every change is journalled in `jobs.log`
before it is answered, and `OUTPUT` is read from the job's file `out/<id>`.
After a restart a job that was `RUNNING` answers `QUEUED` until it runs again.

## Worker to server

| Message | Meaning |
|---|---|
| `HELLO <K>` | first message on the connection; the worker runs at most K jobs at once |
| `REPORT <id> <state> <num> <nbytes>` + `<nbytes raw>` | a job finished; state is `DONE`, `KILLED_TIMEOUT`, `KILLED_SIGNAL` or `CANCELLED`; `num` is the exit code for `DONE`, the signal number for `KILLED_SIGNAL`, otherwise 0 |
| `GOODBYE` | the worker is leaving on purpose |

## Server to worker

| Message | Meaning |
|---|---|
| `RUN <id> <timeout> <command...>` | run this job now; a slot has been reserved for it |
| `CANCEL <id>` | kill this job's process group; report it as `CANCELLED` |

## Why the framing is safe

A command can contain spaces, quotes and pipes, but it cannot contain a newline,
so putting it at the end of a line needs no escaping. Everything before it is a
fixed number of fields, so the parser takes `n` tokens and keeps the remainder
verbatim.

`read_line()` in `net.h` reads one byte at a time and stops at `\n`. It can
therefore never swallow the first byte of a payload that follows the line on the
same socket. The server uses its own buffered reader for client and worker
connections, because those sockets are non-blocking and a half-arrived line must
not block the other connections.
