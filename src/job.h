/* job.h — the job record and the one table that holds every job.
   Only the server uses it.

   Two of the spec's design rules live here:
     1. every job is in ONE table, and every state change goes through ONE
        function, job_set_state(); nobody else writes j->state;
     2. a job record can be written out as one line of text and read back
        (job_to_line / job_from_line), even though nothing persists it yet. */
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
    char  *out;                  /* captured output, malloc'd, NOT 0-terminated */
    size_t out_len;
} job_t;

/* Create a QUEUED job and give it the next id. NULL if the table is full. */
job_t *job_new(const char *cmd, int timeout, int priority);

/* Find a job by its id text. NULL if this server never issued it. */
job_t *job_find(const char *id);

/* Call f(j, arg) for every job in the table, oldest first. */
void job_foreach(void (*f)(job_t *, void *), void *arg);

/* THE one function that changes a job's state. It also logs the change, so
   the server's output is a trace of every job's life. */
void job_set_state(job_t *j, jstate s, int code);

/* Has the job reached a final state (DONE / KILLED / CANCELLED)? */
int job_finished(const job_t *j);

/* "QUEUED", "DONE 0", "KILLED SIGNAL 9", ... — what the client prints. */
void job_state_text(const job_t *j, char *buf, size_t size);

/* The record as one line of text, and back again. */
void job_to_line(const job_t *j, char *buf, size_t size);
int  job_from_line(const char *line, job_t *j);

#endif /* JOB_H */
