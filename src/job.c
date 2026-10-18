/* job.c — the job table. See job.h for the two rules it enforces. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "job.h"

/* memset() leaves a new job QUEUED only because QUEUED is the zero state. */
_Static_assert(J_QUEUED == 0, "J_QUEUED must be the zero state");

static job_t table[MAX_JOBS];
static int   next_num = 1;          /* T5-1 is the first id we issue */

job_t *job_new(const char *cmd, int timeout, int priority) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (table[i].used) continue;
        job_t *j = &table[i];
        memset(j, 0, sizeof *j);
        j->used = 1;
        j->num  = next_num++;
        snprintf(j->id, sizeof j->id, "T%d-%d", TEAM_NO, j->num);
        snprintf(j->cmd, sizeof j->cmd, "%s", cmd);
        j->timeout      = timeout;
        j->priority     = priority;
        j->eff_priority = priority;
        j->queued_at    = time(NULL);
        j->worker       = -1;         /* state is J_QUEUED, from memset */
        printf("job %s accepted: \"%s\" timeout %d priority %d\n",
               j->id, j->cmd, timeout, priority);
        fflush(stdout);
        return j;
    }
    return NULL;
}

job_t *job_find(const char *id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (table[i].used && strcmp(table[i].id, id) == 0)
            return &table[i];
    return NULL;
}

/* Table slots are filled in increasing id order and never freed, so walking
   the array is walking the jobs oldest first. */
void job_foreach(void (*f)(job_t *, void *), void *arg) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (table[i].used) f(&table[i], arg);
}

static const char *state_name(jstate s) {
    switch (s) {
    case J_QUEUED:         return "QUEUED";
    case J_RUNNING:        return "RUNNING";
    case J_DONE:           return "DONE";
    case J_KILLED_TIMEOUT: return "KILLED TIMEOUT";
    case J_KILLED_SIGNAL:  return "KILLED SIGNAL";
    case J_CANCELLED:      return "CANCELLED";
    }
    return "?";
}

void job_set_state(job_t *j, jstate s, int code) {
    j->state = s;                       /* the ONLY assignment in the program */
    j->code  = code;
    if (s == J_QUEUED) {                /* back in the queue: restart aging   */
        j->queued_at    = time(NULL);
        j->eff_priority = j->priority;
        j->worker       = -1;
        j->cancel_sent  = 0;
    }
    char text[64];
    job_state_text(j, text, sizeof text);
    printf("job %s -> %s\n", j->id, text);
    fflush(stdout);
}

int job_finished(const job_t *j) {
    return j->state != J_QUEUED && j->state != J_RUNNING;
}

void job_state_text(const job_t *j, char *buf, size_t size) {
    if (j->state == J_DONE || j->state == J_KILLED_SIGNAL)
        snprintf(buf, size, "%s %d", state_name(j->state), j->code);
    else
        snprintf(buf, size, "%s", state_name(j->state));
}

/* One line: num state code timeout priority queued_at command
   The command goes last because it may contain spaces. */
void job_to_line(const job_t *j, char *buf, size_t size) {
    snprintf(buf, size, "%d %d %d %d %d %ld %s",
             j->num, (int)j->state, j->code, j->timeout, j->priority,
             (long)j->queued_at, j->cmd);
}

int job_from_line(const char *line, job_t *j) {
    int num, st, code, timeout, prio;
    long queued;
    if (sscanf(line, "%d %d %d %d %d %ld", &num, &st, &code, &timeout, &prio,
               &queued) != 6)
        return -1;
    if (st < J_QUEUED || st > J_CANCELLED) return -1;
    memset(j, 0, sizeof *j);
    j->used = 1;
    j->num  = num;
    snprintf(j->id, sizeof j->id, "T%d-%d", TEAM_NO, num);
    snprintf(j->cmd, sizeof j->cmd, "%s", rest_after(line, 6));
    j->timeout  = timeout;
    j->priority = prio;
    job_set_state(j, (jstate)st, code);   /* even a restore goes through it */
    j->queued_at = (time_t)queued;        /* keep the original queue time   */
    return 0;
}
