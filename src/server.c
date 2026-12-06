/* server.c — the job runner's server: one process, always running.

   It accepts clients and workers on the same port, keeps the table of jobs,
   and, whenever a worker has a free slot, picks the next QUEUED job with the
   scheduling policy and sends it there.

   Everything happens in ONE process, driven by poll(): the job table is plain
   memory, so there are no locks and no races. A connection is only read when
   poll() says it is readable, and then with a single read(), so a client that
   connects and says nothing costs nothing and blocks nobody.

   Part 2: the server remembers. Every change of a job is first written to
   the journal jobs.log (see job.c), and every finished job's output is first
   written to out/<id>; only then is the change made and anybody answered.
   At start the journal is replayed, so a server killed with kill -9 and
   started again in the same directory has lost nothing.

   Usage: ./server <port> [priority|fifo]      (default: priority)
   kill -USR1 <server pid> switches between the two policies while it runs. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "net.h"
#include "proto.h"
#include "job.h"

#define MAX_CONN   128
#define INBUF      65536          /* per connection: lines and payload bytes */
#define TICK_MS    250            /* poll timeout: how often aging runs      */
#define AGING_SECS 5              /* a waiting job gains 1 priority per 5 s  */
#define SEND_TIMEOUT 2            /* seconds a write may block on one peer   */
#define JOURNAL    "jobs.log"     /* in the directory the server started in  */
#define OUT_DIR    "out"          /* one file per finished job: out/T5-7     */

/* ---------------------------------------------------------------------------
   Connections
   ------------------------------------------------------------------------- */

enum { K_NEW, K_CLIENT, K_WORKER };   /* we learn which from the first line */

typedef struct {
    int    fd;                  /* -1: this slot is free                    */
    int    kind;
    char   in[INBUF];           /* bytes read but not yet processed         */
    size_t in_len;

    /* workers only */
    int    wnum;                /* worker 1, worker 2, ... in the log       */
    int    k;                   /* K it announced in HELLO                  */
    int    free_slots;

    /* a REPORT whose payload has not fully arrived yet */
    int    rep_active;
    char   rep_id[ID_MAX];
    jstate rep_state;
    int    rep_num;
    char  *rep_buf;
    size_t rep_need, rep_got;
} conn_t;

static conn_t conns[MAX_CONN];
static int    worker_count = 0;

enum { POLICY_PRIORITY, POLICY_FIFO };
static int policy = POLICY_PRIORITY;

static volatile sig_atomic_t stop = 0;
static volatile sig_atomic_t switch_policy = 0;
static void on_term(int sig) { (void)sig; stop = 1; }
static void on_usr1(int sig) { (void)sig; switch_policy = 1; }

/* ---------------------------------------------------------------------------
   The scheduling policy
   ------------------------------------------------------------------------- */

/* Is a queued at an earlier time than b (ties: lower id first)? */
static int older(const job_t *a, const job_t *b) {
    if (a->queued_at != b->queued_at) return a->queued_at < b->queued_at;
    return a->num < b->num;
}

static void pick(job_t *j, void *arg) {
    job_t **best = arg;
    if (j->state != J_QUEUED) return;
    if (*best == NULL) { *best = j; return; }
    if (policy == POLICY_PRIORITY && j->eff_priority != (*best)->eff_priority) {
        if (j->eff_priority > (*best)->eff_priority) *best = j;
        return;
    }
    if (older(j, *best)) *best = j;     /* FIFO, or a priority tie */
}

/* The next QUEUED job to run, or NULL.
   Priority: highest effective priority first, the oldest among equals.
   With every job at the default priority 0 this is exactly FIFO. */
static job_t *policy_next(void) {
    job_t *best = NULL;
    job_foreach(pick, &best);
    return best;
}

/* Aging. Under plain priority a steady stream of priority-9 jobs would make
   a priority-0 job wait forever. Every AGING_SECS a waiting job gains one
   level, up to 9; at 9 it ties with the newcomers and wins the tie because
   it is older. So nothing waits more than about 9 * AGING_SECS seconds. */
static void age(job_t *j, void *arg) {
    time_t now = *(time_t *)arg;
    if (j->state != J_QUEUED) return;
    int e = j->priority + (int)((now - j->queued_at) / AGING_SECS);
    if (e > 9) e = 9;
    if (e != j->eff_priority) {
        j->eff_priority = e;
        printf("job %s aged to priority %d\n", j->id, e);
    }
}

static void reset_aging(job_t *j, void *arg) {
    (void)arg;
    if (j->state == J_QUEUED) j->eff_priority = j->priority;
}

/* SIGUSR1: switch policy live. The queue is untouched; only the rule that
   picks from it changes. Aging restarts from each job's own priority. */
static void maybe_switch_policy(void) {
    if (!switch_policy) return;
    switch_policy = 0;
    policy = (policy == POLICY_FIFO) ? POLICY_PRIORITY : POLICY_FIFO;
    job_foreach(reset_aging, NULL);
    printf("server: policy switched to %s\n",
           policy == POLICY_FIFO ? "fifo" : "priority with aging");
}

static void age_tick(void) {
    if (policy != POLICY_PRIORITY) return;
    time_t now = time(NULL);
    job_foreach(age, &now);
}

/* ---------------------------------------------------------------------------
   Connection housekeeping
   ------------------------------------------------------------------------- */

/* Drop the first n bytes of a connection's input buffer. */
static void consume(conn_t *c, size_t n) {
    memmove(c->in, c->in + n, c->in_len - n);
    c->in_len -= n;
}

/* When a worker disappears, every job it was still running goes back to
   the queue; a job that was already cancelled just forgets the worker. */
static void release_job(job_t *j, void *arg) {
    int ci = *(int *)arg;
    if (j->worker != ci) return;
    if (j->state == J_RUNNING) {
        printf("job %s requeued: its worker left\n", j->id);
        job_set_state(j, J_QUEUED, 0);
    } else {
        j->worker = -1;
    }
}

static void close_conn(int ci) {
    conn_t *c = &conns[ci];
    if (c->fd < 0) return;
    if (c->kind == K_WORKER) {
        printf("worker %d disconnected\n", c->wnum);
        job_foreach(release_job, &ci);
    }
    free(c->rep_buf);
    c->rep_buf = NULL;
    close(c->fd);
    c->fd = -1;
}

static void accept_one(int L) {
    int fd = accept(L, NULL, NULL);
    if (fd < 0) return;                 /* a client gave up; not our problem */

    int ci = -1;
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd < 0) { ci = i; break; }
    if (ci < 0) { close(fd); return; }  /* full: refuse rather than block   */

    /* A peer that stops reading cannot hold the whole server hostage. */
    struct timeval tv = { SEND_TIMEOUT, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    conn_t *c = &conns[ci];
    c->fd = fd;
    c->kind = K_NEW;
    c->in_len = 0;
    c->rep_active = 0;
    c->rep_buf = NULL;
}

/* ---------------------------------------------------------------------------
   Talking to workers
   ------------------------------------------------------------------------- */

/* The worker with the most free slots, or -1 if every worker is full. */
static int free_worker(void) {
    int best = -1;
    for (int i = 0; i < MAX_CONN; i++) {
        conn_t *c = &conns[i];
        if (c->fd < 0 || c->kind != K_WORKER || c->free_slots <= 0) continue;
        if (best < 0 || c->free_slots > conns[best].free_slots) best = i;
    }
    return best;
}

/* While some worker has a free slot and some job is queued, send one. */
static void dispatch(void) {
    for (;;) {
        int w = free_worker();
        if (w < 0) return;
        job_t *j = policy_next();
        if (j == NULL) return;

        char line[LINE_MAX_];
        snprintf(line, sizeof line, "RUN %s %d %s", j->id, j->timeout, j->cmd);
        if (write_line(conns[w].fd, line) < 0) {
            close_conn(w);              /* that worker is gone; try another */
            continue;
        }
        conns[w].free_slots--;
        j->worker = w;
        printf("job %s sent to worker %d (priority %d, effective %d)\n",
               j->id, conns[w].wnum, j->priority, j->eff_priority);
        job_set_state(j, J_RUNNING, 0);
    }
}

/* out/T5-7 — where a job's output lives, for fetch, across restarts. */
static void out_path(const char *id, char *buf, size_t size) {
    snprintf(buf, size, OUT_DIR "/%s", id);
}

/* Save a job's output in its own file BEFORE the job is journalled as
   finished: a journal that says DONE always has its output beside it.
   Written to a temporary name, fsync'd, then renamed, so out/<id> is either
   the whole output or not there at all. */
static int save_output(const char *id, const char *buf, size_t len) {
    char path[64], tmp[72];
    out_path(id, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { perror(tmp); return -1; }
    int bad = (len > 0 && write_all(fd, buf, len) < 0) || fsync(fd) < 0;
    close(fd);
    if (bad || rename(tmp, path) < 0) {
        perror(path);
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* The whole payload of a REPORT has arrived. */
static void finish_report(int ci) {
    conn_t *c = &conns[ci];
    job_t *j = job_find(c->rep_id);

    if (j != NULL && j->worker == ci) {
        c->free_slots++;
        j->worker = -1;
        save_output(j->id, c->rep_buf, c->rep_got);   /* 1. the output file */
        /* 2. the journal and the table. A job cancelled while it ran already
           says CANCELLED: the client was told so, and that is what it stays. */
        if (!job_finished(j))
            job_set_state(j, c->rep_state, c->rep_num);
        printf("job %s finished on worker %d\n", j->id, c->wnum);
    }
    free(c->rep_buf);                   /* the output is in its file now */
    c->rep_buf = NULL;
    c->rep_active = 0;
}

/* A worker reports only final states. */
static int parse_report_state(const char *s, jstate *out) {
    if (job_state_from_name(s, out) < 0) return -1;
    return (*out == J_QUEUED || *out == J_RUNNING) ? -1 : 0;
}

/* No journal means an empty table, and ids start again at T5-1: output files
   left from an older table would answer for the wrong jobs. Remove them. */
static void clear_stale_output(void) {
    DIR *d = opendir(OUT_DIR);
    if (d == NULL) return;
    char prefix[16], path[300];
    snprintf(prefix, sizeof prefix, "T%d-", TEAM_NO);
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) != 0) continue;
        snprintf(path, sizeof path, OUT_DIR "/%s", e->d_name);
        if (unlink(path) == 0) n++;
    }
    closedir(d);
    if (n > 0) printf("server: no journal, removed %d old output file(s)\n", n);
}

/* Answer FETCH from out/<id>. A finished job with no file (cancelled before
   it ever ran) has empty output. */
static void send_output(int fd, const job_t *j) {
    char path[64];
    out_path(j->id, path, sizeof path);
    int in = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (in < 0 || fstat(in, &st) < 0) {
        if (in >= 0) close(in);
        write_line(fd, "OUTPUT 0");
        return;
    }
    WRITE_LINEF(fd, "OUTPUT %lld", (long long)st.st_size);
    char buf[65536];
    off_t left = st.st_size;
    while (left > 0) {
        ssize_t r = read(in, buf, sizeof buf < (size_t)left ? sizeof buf : (size_t)left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0 || write_all(fd, buf, (size_t)r) < 0) break;
        left -= r;
    }
    close(in);
}

static void worker_line(int ci, const char *line) {
    conn_t *c = &conns[ci];
    char st[32], id[ID_MAX];
    int num;
    long n;

    if (sscanf(line, "REPORT %31s %31s %d %ld", id, st, &num, &n) == 4) {
        if (n < 0 || n > OUT_MAX || parse_report_state(st, &c->rep_state) < 0) {
            close_conn(ci);             /* a broken worker: drop it */
            return;
        }
        snprintf(c->rep_id, sizeof c->rep_id, "%s", id);
        c->rep_num  = num;
        c->rep_need = (size_t)n;
        c->rep_got  = 0;
        c->rep_buf  = malloc(n > 0 ? (size_t)n : 1);
        c->rep_active = 1;              /* process() now collects the bytes */
        return;
    }
    if (strcmp(line, "GOODBYE") == 0) {
        close_conn(ci);
        return;
    }
    /* Anything else from a worker is ignored. */
}

/* ---------------------------------------------------------------------------
   Talking to clients — one request, one answer, then the connection closes
   ------------------------------------------------------------------------- */

static void client_line(int ci, const char *line) {
    int fd = conns[ci].fd;
    char id[ID_MAX];
    int timeout, prio;
    job_t *j;

    printf("client connected: %s\n", line);

    if (sscanf(line, "SUBMIT %d %d", &timeout, &prio) == 2) {
        const char *cmd = rest_after(line, 3);
        if (timeout < 1 || prio < 0 || prio > 9 || *cmd == '\0'
                || strlen(cmd) >= CMD_MAX) {
            write_line(fd, "ERR bad submit");
        } else if ((j = job_new(cmd, timeout, prio)) == NULL) {
            write_line(fd, "ERR job not accepted (table full or journal not written)");
        } else {
            WRITE_LINEF(fd, "ID %s", j->id);
        }

    } else if (sscanf(line, "STATUS %31s", id) == 1) {
        if ((j = job_find(id)) == NULL) {
            WRITE_LINEF(fd, "UNKNOWN %s", id);
        } else {
            char text[64];
            job_state_text(j, text, sizeof text);
            WRITE_LINEF(fd, "STATE %s %s", j->id, text);
        }

    } else if (sscanf(line, "CANCEL %31s", id) == 1) {
        if ((j = job_find(id)) == NULL) {
            WRITE_LINEF(fd, "UNKNOWN %s", id);
        } else if (job_finished(j)) {
            WRITE_LINEF(fd, "ALREADY_FINISHED %s", j->id);
        } else {
            /* Journal first: CANCELLED is on the disk before anybody hears
               of it, the worker included. */
            int was_running = (j->state == J_RUNNING);
            job_set_state(j, J_CANCELLED, 0);
            /* A running job lives on a worker, and only the worker can
               signal it. Its slot is freed when the worker's REPORT comes. */
            if (was_running && j->worker >= 0 && !j->cancel_sent) {
                char msg[LINE_MAX_];
                snprintf(msg, sizeof msg, "CANCEL %s", j->id);
                j->cancel_sent = 1;
                if (write_line(conns[j->worker].fd, msg) < 0)
                    close_conn(j->worker);
            }
            WRITE_LINEF(fd, "CANCELLED %s", j->id);
        }

    } else if (sscanf(line, "FETCH %31s", id) == 1) {
        if ((j = job_find(id)) == NULL) {
            WRITE_LINEF(fd, "UNKNOWN %s", id);
        } else if (!job_finished(j)) {
            WRITE_LINEF(fd, "NOTFINISHED %s", j->id);
        } else {
            send_output(fd, j);
        }

    } else {
        write_line(fd, "ERR unknown request");
    }

    close_conn(ci);
}

/* ---------------------------------------------------------------------------
   Reading
   ------------------------------------------------------------------------- */

static void handle_line(int ci, const char *line) {
    conn_t *c = &conns[ci];
    int k;

    if (c->kind == K_NEW) {
        if (sscanf(line, "HELLO %d", &k) == 1 && k >= 1) {
            c->kind = K_WORKER;
            c->k = c->free_slots = k;
            c->wnum = ++worker_count;
            printf("worker %d connected, K=%d\n", c->wnum, k);
            return;
        }
        c->kind = K_CLIENT;
    }
    if (c->kind == K_CLIENT) client_line(ci, line);
    else                     worker_line(ci, line);
}

/* Take whatever is in the buffer: payload bytes first if a REPORT is
   waiting for them, otherwise whole lines. A half line just stays here
   until the rest arrives — or until the peer hangs up and it is dropped. */
static void process(int ci) {
    conn_t *c = &conns[ci];
    while (c->fd >= 0) {
        if (c->rep_active) {
            size_t take = c->rep_need - c->rep_got;
            if (take > c->in_len) take = c->in_len;
            memcpy(c->rep_buf + c->rep_got, c->in, take);
            c->rep_got += take;
            consume(c, take);
            if (c->rep_got < c->rep_need) return;   /* wait for more */
            finish_report(ci);
            continue;
        }

        char *nl = memchr(c->in, '\n', c->in_len);
        if (nl == NULL) {
            if (c->in_len == INBUF) close_conn(ci);  /* no line this long */
            return;
        }
        size_t len = (size_t)(nl - c->in);
        if (len >= LINE_MAX_) { close_conn(ci); return; }

        char line[LINE_MAX_];
        memcpy(line, c->in, len);
        line[len] = '\0';
        if (len > 0 && line[len - 1] == '\r') line[len - 1] = '\0';
        consume(c, len + 1);
        handle_line(ci, line);
    }
}

/* poll() said this connection is readable: exactly one read(), never more,
   so it cannot block. read() == 0 is the peer hanging up — a client that
   died half way through a request ends here, and its half line goes with it. */
static void on_readable(int ci) {
    conn_t *c = &conns[ci];
    ssize_t r = read(c->fd, c->in + c->in_len, INBUF - c->in_len);
    if (r < 0 && errno == EINTR) return;
    if (r <= 0) { close_conn(ci); return; }
    c->in_len += (size_t)r;
    process(ci);
}

/* ---------------------------------------------------------------------------
   main
   ------------------------------------------------------------------------- */

int main(int argc, char *argv[]) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: %s <port> [priority|fifo]\n", argv[0]);
        return 1;
    }
    int port = atoi(argv[1]);
    if (argc == 3) {
        if      (strcmp(argv[2], "fifo") == 0)     policy = POLICY_FIFO;
        else if (strcmp(argv[2], "priority") == 0) policy = POLICY_PRIORITY;
        else { fprintf(stderr, "unknown policy %s\n", argv[2]); return 1; }
    }

    setvbuf(stdout, NULL, _IOLBF, 0);   /* one event, one line, even in a file */

    /* Handle SIGTERM, do not die from it. No SA_RESTART, so poll() is
       interrupted and the loop sees `stop` at once. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);           /* a vanished peer is an error, not death */

    for (int i = 0; i < MAX_CONN; i++) conns[i].fd = -1;

    int L = server_listen(port);        /* SO_REUSEADDR is set in net.h */
    printf("server: listening on port %d\n", port);
    printf("server: policy %s\n", policy == POLICY_FIFO ? "fifo" : "priority with aging");

    /* Part 2: get the table back before anybody is served. The poll loop has
       not started, so no client can see a half-restored table. */
    if (mkdir(OUT_DIR, 0755) < 0 && errno != EEXIST) { perror(OUT_DIR); return 1; }
    if (access(JOURNAL, F_OK) < 0) clear_stale_output();
    if (job_journal_start(JOURNAL) < 0) { perror(JOURNAL); return 1; }

    struct pollfd pfd[MAX_CONN + 1];
    int           who[MAX_CONN + 1];    /* pfd[k] belongs to conns[who[k]] */

    while (!stop) {
        int n = 0;
        pfd[n].fd = L; pfd[n].events = POLLIN; who[n] = -1; n++;
        for (int i = 0; i < MAX_CONN; i++) {
            if (conns[i].fd < 0) continue;
            pfd[n].fd = conns[i].fd; pfd[n].events = POLLIN; who[n] = i; n++;
        }

        int ready = poll(pfd, (nfds_t)n, TICK_MS);
        if (ready < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        for (int k = 1; k < n; k++) {
            int ci = who[k];
            if (conns[ci].fd != pfd[k].fd) continue;  /* closed this round */
            if (pfd[k].revents & (POLLIN | POLLHUP | POLLERR))
                on_readable(ci);
        }
        if (pfd[0].revents & POLLIN) accept_one(L);

        maybe_switch_policy();
        age_tick();
        dispatch();
    }

    printf("server: SIGTERM received, shutting down\n");
    close(L);
    job_journal_close();
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0) close(conns[i].fd);
    return 0;
}
