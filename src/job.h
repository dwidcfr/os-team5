/* job.h — the job record, the one table that holds every job, and the
   journal that makes the table survive a server crash. Only the server uses it.

   The design rules live here:
     1. every job is in ONE table, and every state change goes through ONE
        function, job_set_state(); nobody else writes j->state;
     2. every change is first written as one line of text into the journal
        (jobs.log, via journal.h), and only then applied to the table and
        answered. At start the server reads the journal from the top and
        applies every line again: the table is back.

   The journal has two kinds of line:
       SUBMIT <id> <timeout> <priority> <time> <command...>
       STATE  <id> <STATE> <code> <time>
   STATE is QUEUED, RUNNING, DONE, KILLED_TIMEOUT, KILLED_SIGNAL or CANCELLED;
   code is the exit code for DONE, the signal for KILLED_SIGNAL, otherwise 0;
   time is when the change happened (seconds since 1970), so the queue keeps
   its order and its aging across a restart. */
#ifndef JOB_H
#define JOB_H

#include <stddef.h>
#include <time.h>
#include "proto.h"

#define MAX_JOBS 4096

typedef struct {
    int    used;                 /* is this slot of the table taken?          */
    int    num;                  /* the 7 in T5-7                             */
    char   id[ID_MAX];           /* "T5-7"                                    */
    char   cmd[CMD_MAX];         /* the command, exactly as the client sent it */
    int    timeout;              /* seconds                                   */
    int    priority;             /* 0..9 as submitted                         */
    int    eff_priority;         /* priority after aging, 0..9                */
    time_t queued_at;            /* when it (last) entered the queue          */
    jstate state;
    int    code;                 /* exit code for DONE, signal for KILLED SIGNAL */
    int    worker;               /* index of the worker running it, or -1     */
    int    cancel_sent;          /* CANCEL already sent to the worker         */
} job_t;

/* At server start: read the journal at `path` from the top and apply every
   line (a missing journal is an empty table), then open it for appending.
   Every job that was RUNNING when the old server died goes back to QUEUED —
   a change that is journalled like any other. Returns the number of jobs
   restored, or -1 if the journal cannot be opened for writing. */
int job_journal_start(const char *path);

/* Close the journal (clean shutdown). */
void job_journal_close(void);

/* Change the table as one journal line says. NEVER writes to the journal —
   that is what makes replay possible. Returns 0, or -1 for a line it does not
   understand (that line is skipped). */
int job_apply(const char *line);

/* Journal a new QUEUED job, then create it with the next id. NULL if the
   table is full or the line could not be written: then no id is promised. */
job_t *job_new(const char *cmd, int timeout, int priority);

/* Find a job by its id text. NULL if this server never issued it. */
job_t *job_find(const char *id);

/* Call f(j, arg) for every job in the table, oldest first. */
void job_foreach(void (*f)(job_t *, void *), void *arg);

/* THE one function that changes a job's state: journal the line first, then
   apply it. It also logs the change, so the server's output is a trace of
   every job's life. Returns 0, or -1 if the journal line was not written
   (the change is still made in memory, and the failure is logged). */
int job_set_state(job_t *j, jstate s, int code);

/* Has the job reached a final state (DONE / KILLED / CANCELLED)? */
int job_finished(const job_t *j);

/* "QUEUED", "DONE 0", "KILLED SIGNAL 9", ... — what the client prints. */
void job_state_text(const job_t *j, char *buf, size_t size);

/* "QUEUED", "KILLED_TIMEOUT", ... — the one-word name in the journal and in
   a worker's REPORT; and back. job_state_from_name returns -1 if unknown. */
const char *job_state_name(jstate s);
int job_state_from_name(const char *name, jstate *out);

#endif /* JOB_H */
