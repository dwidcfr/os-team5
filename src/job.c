/* job.c — the job table and its journal. See job.h for the rules it enforces.

   The order is the whole point:   journal_append()  →  job_apply()  →  answer.
   A line is on the disk (journal_append fsyncs it) before the table changes,
   and the table changes before the server answers anybody. So once a client
   has printed an id, the line that created it is on the disk, and a server
   killed with kill -9 at any moment finds it again at start. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "job.h"
#include "journal.h"

static job_t table[MAX_JOBS];
static int   njobs    = 0;          /* slots 0..njobs-1 are used, in id order */
static int   next_num = 1;          /* T5-1 is the first id we issue          */
static int   jfd      = -1;         /* the journal, open for appending        */

/* ---------------------------------------------------------------------------
   State names
   ------------------------------------------------------------------------- */

static const char *const names[] = {
    [J_QUEUED]         = "QUEUED",
    [J_RUNNING]        = "RUNNING",
    [J_DONE]           = "DONE",
    [J_KILLED_TIMEOUT] = "KILLED_TIMEOUT",
    [J_KILLED_SIGNAL]  = "KILLED_SIGNAL",
    [J_CANCELLED]      = "CANCELLED",
};

const char *job_state_name(jstate s) {
    if (s < J_QUEUED || s > J_CANCELLED) return "?";
    return names[s];
}

int job_state_from_name(const char *name, jstate *out) {
    for (int s = J_QUEUED; s <= J_CANCELLED; s++)
        if (strcmp(name, names[s]) == 0) { *out = (jstate)s; return 0; }
    return -1;
}

/* ---------------------------------------------------------------------------
   apply — the only code that changes the table. It never writes the journal:
   at start it is called alone, once per journal line; while the server runs
   it is called right after the same line was appended.
   ------------------------------------------------------------------------- */

static int apply_submit(const char *line) {
    char id[ID_MAX];
    int timeout, prio, team, num;
    long t;
    if (sscanf(line, "SUBMIT %31s %d %d %ld", id, &timeout, &prio, &t) != 4)
        return -1;
    const char *cmd = rest_after(line, 5);
    if (sscanf(id, "T%d-%d", &team, &num) != 2 || team != TEAM_NO || num < 1
            || *cmd == '\0' || strlen(cmd) >= CMD_MAX)
        return -1;
    if (job_find(id) != NULL || njobs == MAX_JOBS)
        return -1;

    job_t *j = &table[njobs++];
    memset(j, 0, sizeof *j);
    j->used = 1;
    j->num  = num;
    snprintf(j->id, sizeof j->id, "%s", id);
    snprintf(j->cmd, sizeof j->cmd, "%s", cmd);
    j->timeout      = timeout;
    j->priority     = prio;
    j->eff_priority = prio;
    j->queued_at    = (time_t)t;
    j->state        = J_QUEUED;
    j->worker       = -1;
    if (num >= next_num) next_num = num + 1;   /* ids continue after the old */
    return 0;
}

static int apply_state(const char *line) {
    char id[ID_MAX], name[32];
    int code;
    long t;
    jstate s;
    if (sscanf(line, "STATE %31s %31s %d %ld", id, name, &code, &t) != 4)
        return -1;
    job_t *j = job_find(id);
    if (j == NULL || job_state_from_name(name, &s) < 0)
        return -1;

    j->state = s;                       /* the ONLY assignment in the program */
    j->code  = code;
    if (s == J_QUEUED) {                /* back in the queue: restart aging   */
        j->queued_at    = (time_t)t;
        j->eff_priority = j->priority;
        j->worker       = -1;
        j->cancel_sent  = 0;
    }
    return 0;
}

int job_apply(const char *line) {
    if (strncmp(line, "SUBMIT ", 7) == 0) return apply_submit(line);
    if (strncmp(line, "STATE ", 6) == 0)  return apply_state(line);
    return -1;
}

/* ---------------------------------------------------------------------------
   The journal
   ------------------------------------------------------------------------- */

/* Write first: the line is on the disk, or we say so. */
static int journal_write(const char *line) {
    if (jfd < 0 || journal_append(jfd, line) < 0) {
        fprintf(stderr, "server: journal write failed: %s\n", line);
        return -1;
    }
    return 0;
}

static void requeue_running(job_t *j, void *arg) {
    (void)arg;
    if (j->state != J_RUNNING) return;
    printf("job %s requeued: it was running when the server stopped\n", j->id);
    job_set_state(j, J_QUEUED, 0);
}

int job_journal_start(const char *path) {
    /* 1. Replay: apply alone, so no line is written a second time. */
    char line[JOURNAL_LINE];
    int r = journal_read_open(path);       /* -1: no journal yet, empty table */
    int lines = 0, skipped = 0;
    while (journal_next(r, line, sizeof line) == 1) {
        lines++;
        if (job_apply(line) < 0) skipped++;
    }
    journal_read_close(r);

    /* 2. Open for appending; a torn last line is cut off here. */
    jfd = journal_open(path);
    if (jfd < 0) return -1;
    fcntl(jfd, F_SETFD, FD_CLOEXEC);

    printf("server: journal %s: %d line(s) replayed, %d skipped, %d job(s), "
           "next id T%d-%d\n", path, lines, skipped, njobs, TEAM_NO, next_num);

    /* 3. Nothing is running any more: those jobs run again from the start. */
    job_foreach(requeue_running, NULL);
    return njobs;
}

void job_journal_close(void) {
    if (jfd >= 0) close(jfd);
    jfd = -1;
}

/* ---------------------------------------------------------------------------
   The table
   ------------------------------------------------------------------------- */

job_t *job_new(const char *cmd, int timeout, int priority) {
    if (njobs == MAX_JOBS) return NULL;

    char id[ID_MAX], line[JOURNAL_LINE];
    snprintf(id, sizeof id, "T%d-%d", TEAM_NO, next_num);
    snprintf(line, sizeof line, "SUBMIT %s %d %d %ld %s",
             id, timeout, priority, (long)time(NULL), cmd);

    if (journal_write(line) < 0) return NULL;  /* not on disk: promise nothing */
    if (job_apply(line) < 0) return NULL;

    job_t *j = job_find(id);
    printf("job %s accepted: \"%s\" timeout %d priority %d\n",
           j->id, j->cmd, timeout, priority);
    fflush(stdout);
    return j;
}

job_t *job_find(const char *id) {
    for (int i = 0; i < njobs; i++)
        if (strcmp(table[i].id, id) == 0)
            return &table[i];
    return NULL;
}

/* Slots are filled in increasing id order and never freed, so walking the
   array is walking the jobs oldest first. */
void job_foreach(void (*f)(job_t *, void *), void *arg) {
    for (int i = 0; i < njobs; i++)
        f(&table[i], arg);
}

int job_set_state(job_t *j, jstate s, int code) {
    char line[JOURNAL_LINE];
    snprintf(line, sizeof line, "STATE %s %s %d %ld",
             j->id, job_state_name(s), code, (long)time(NULL));

    int rc = journal_write(line);       /* 1. the disk          */
    job_apply(line);                    /* 2. the table         */

    char text[64];                      /* 3. the trace         */
    job_state_text(j, text, sizeof text);
    printf("job %s -> %s\n", j->id, text);
    fflush(stdout);
    return rc;                          /* the caller answers after this */
}

int job_finished(const job_t *j) {
    return j->state != J_QUEUED && j->state != J_RUNNING;
}

void job_state_text(const job_t *j, char *buf, size_t size) {
    switch (j->state) {
    case J_DONE:           snprintf(buf, size, "DONE %d", j->code);          break;
    case J_KILLED_SIGNAL:  snprintf(buf, size, "KILLED SIGNAL %d", j->code); break;
    case J_KILLED_TIMEOUT: snprintf(buf, size, "KILLED TIMEOUT");            break;
    default:               snprintf(buf, size, "%s", job_state_name(j->state));
    }
}
