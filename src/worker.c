/* worker.c — runs jobs for the server, on another machine.

   It connects to the server, says how many jobs it can run at once (K),
   and then loops: receive a job, fork and exec it through /bin/sh, capture
   its output through a pipe, kill it if it outlives its timeout, reap it,
   and report honestly how it ended.

   One process, driven by poll(): the server socket, a self-pipe that the
   SIGCHLD and SIGTERM handlers write to, and the read end of every running
   job's output pipe. Only run_job() calls fork().

   Usage: ./worker <server-host> <server-port> [K]        (default K = 1)  */
#define _GNU_SOURCE                  /* pipe2() */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "net.h"
#include "proto.h"

#define MAX_K     64
#define TICK_MS   250

/* Why the worker itself killed a job. waitpid() only says "killed by
   signal 9"; it cannot tell a timeout from a cancel from somebody else's
   kill, so the worker writes the reason down BEFORE it sends the signal. */
enum { R_NONE, R_TIMEOUT, R_CANCEL };

typedef struct {
    int    used;
    char   id[ID_MAX];
    pid_t  pid;              /* the /bin/sh we exec'd                      */
    pid_t  pgid;             /* its process group = pid, see run_job()     */
    int    out_fd;           /* read end of the output pipe; -1 at EOF     */
    long   deadline_ms;      /* monotonic time the timeout fires           */
    int    reason;           /* R_NONE, R_TIMEOUT or R_CANCEL              */
    int    killed;           /* SIGKILL already sent to the group          */
    int    reaped;           /* waitpid() has collected it                 */
    int    status;           /* what waitpid() said                        */
    char  *out;              /* captured output, up to OUT_MAX bytes       */
    size_t out_len;
} slot_t;

static slot_t slots[MAX_K];
static int    K = 1;
static int    server_fd = -1;
static int    wake[2];               /* the self-pipe */

static char   in[LINE_MAX_ * 4];     /* bytes from the server not yet used */
static size_t in_len = 0;

static volatile sig_atomic_t stop = 0;

/* ---------------------------------------------------------------------------
   Signals: the handlers do nothing but poke the self-pipe, so poll() wakes
   up and the main loop does the real work outside the handler.
   ------------------------------------------------------------------------- */

static void poke(void) {
    int saved = errno;
    char b = 1;
    (void)!write(wake[1], &b, 1);    /* non-blocking: a full pipe is fine */
    errno = saved;
}
static void on_chld(int sig) { (void)sig; poke(); }
static void on_term(int sig) { (void)sig; stop = 1; poke(); }

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* ---------------------------------------------------------------------------
   Starting a job — the only fork() in this program
   ------------------------------------------------------------------------- */

static void run_job(const char *id, int timeout, const char *cmd) {
    slot_t *s = NULL;
    for (int i = 0; i < K; i++)
        if (!slots[i].used) { s = &slots[i]; break; }
    if (s == NULL) {                    /* the server promised us a slot */
        fprintf(stderr, "worker: no free slot for %s\n", id);
        return;
    }

    /* O_CLOEXEC on both ends: exec() closes them in the child by itself,
       after dup2() has made copies on 1 and 2. */
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) { perror("pipe2"); return; }

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); close(p[0]); close(p[1]); return; }

    if (pid == 0) {
        /* The child. Its own process group, so that one kill(-pgid) later
           reaches the shell AND everything the shell started. */
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);       /* ignored signals survive exec */
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
        dup2(p[1], STDOUT_FILENO);
        dup2(p[1], STDERR_FILENO);      /* stderr too: `ls /nonexistent` */
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }

    /* The parent. Also set the group from this side, so there is no moment
       in which the child exists but its group does not. */
    setpgid(pid, pid);
    close(p[1]);                        /* only the child writes */
    fcntl(p[0], F_SETFL, O_NONBLOCK);

    memset(s, 0, sizeof *s);
    s->used = 1;
    snprintf(s->id, sizeof s->id, "%s", id);
    s->pid = s->pgid = pid;
    s->out_fd = p[0];
    s->deadline_ms = now_ms() + timeout * 1000L;
    s->reason = R_NONE;
    s->out = malloc(OUT_MAX);
    printf("job %s started: pid %d, timeout %d s: %s\n", id, (int)pid, timeout, cmd);
}

/* Kill a job's whole process group. `why` is recorded first — that is the
   line that later turns this kill into KILLED TIMEOUT or CANCELLED instead
   of a plain KILLED SIGNAL 9. */
static void kill_job(slot_t *s, int why) {
    if (s->killed) return;
    s->reason = why;                    /* <- BEFORE the kill */
    kill(-s->pgid, SIGKILL);            /* negative pid: the whole group */
    s->killed = 1;
}

/* ---------------------------------------------------------------------------
   Collecting: output, exit status, and the report
   ------------------------------------------------------------------------- */

static slot_t *slot_by_pid(pid_t pid) {
    for (int i = 0; i < K; i++)
        if (slots[i].used && slots[i].pid == pid) return &slots[i];
    return NULL;
}

static slot_t *slot_by_id(const char *id) {
    for (int i = 0; i < K; i++)
        if (slots[i].used && strcmp(slots[i].id, id) == 0) return &slots[i];
    return NULL;
}

/* Every exited child is collected here: zero zombies.

   This is the waitpid(-1, ..., WNOHANG) loop from Homework 1 with one extra
   step. waitid(..., WNOWAIT) first LOOKS at an exited child without reaping
   it: while the shell is still a zombie its pid — and so its group id —
   cannot be handed to anybody else, so it is safe to kill whatever the shell
   left behind in its group (`sleep 100 &` would otherwise hold the pipe open
   and EOF would never come). Only then is it reaped. */
static void reap(void) {
    for (;;) {
        siginfo_t info;
        memset(&info, 0, sizeof info);
        if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) < 0) return;
        if (info.si_pid == 0) return;            /* nobody has exited */

        pid_t pid = info.si_pid;
        slot_t *s = slot_by_pid(pid);
        if (s != NULL && !s->killed)
            kill(-s->pgid, SIGKILL);             /* leftovers in the group */

        int st;
        if (waitpid(pid, &st, 0) < 0) return;    /* a zombie: returns at once */
        if (s != NULL) {
            s->reaped = 1;
            s->status = st;
        }
    }
}

/* Read what the job has written. Beyond OUT_MAX we keep reading and throw
   it away, so the job never blocks on a full pipe. */
static void drain(slot_t *s) {
    char tmp[4096];
    for (;;) {
        ssize_t r = read(s->out_fd, tmp, sizeof tmp);
        if (r > 0) {
            size_t room = OUT_MAX - s->out_len;
            size_t keep = (size_t)r < room ? (size_t)r : room;
            memcpy(s->out + s->out_len, tmp, keep);
            s->out_len += keep;
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) { close(s->out_fd); s->out_fd = -1; }   /* EOF */
        return;                         /* r < 0 && EAGAIN: no more for now */
    }
}

/* How did it end? An honest answer, from the status and the reason. */
static void verdict(const slot_t *s, const char **state, int *num) {
    if (WIFEXITED(s->status)) {         /* it finished on its own */
        *state = "DONE";
        *num = WEXITSTATUS(s->status);
    } else if (s->reason == R_TIMEOUT) {
        *state = "KILLED_TIMEOUT"; *num = 0;
    } else if (s->reason == R_CANCEL) {
        *state = "CANCELLED";      *num = 0;
    } else {                            /* somebody else's signal */
        *state = "KILLED_SIGNAL";
        *num = WIFSIGNALED(s->status) ? WTERMSIG(s->status) : 0;
    }
}

/* A job is reported only when BOTH its child has been reaped AND its pipe
   has reached EOF — otherwise the tail of the output would be lost. */
static void report_finished(void) {
    for (int i = 0; i < K; i++) {
        slot_t *s = &slots[i];
        if (!s->used || !s->reaped || s->out_fd >= 0) continue;

        const char *state;
        int num;
        verdict(s, &state, &num);
        printf("job %s finished: %s %d, %zu bytes of output\n",
               s->id, state, num, s->out_len);

        if (server_fd >= 0) {
            char line[LINE_MAX_];
            snprintf(line, sizeof line, "REPORT %s %s %d %zu",
                     s->id, state, num, s->out_len);
            if (write_line(server_fd, line) < 0 ||
                write_all(server_fd, s->out, s->out_len) < 0) {
                close(server_fd);       /* best effort: never a reason to hang */
                server_fd = -1;
            }
        }
        free(s->out);
        memset(s, 0, sizeof *s);
        s->out_fd = -1;
    }
}

static void check_timeouts(void) {
    long t = now_ms();
    for (int i = 0; i < K; i++) {
        slot_t *s = &slots[i];
        if (s->used && !s->reaped && !s->killed && t >= s->deadline_ms) {
            printf("job %s timed out, killing group %d\n", s->id, (int)s->pgid);
            kill_job(s, R_TIMEOUT);
        }
    }
}

/* ---------------------------------------------------------------------------
   Messages from the server
   ------------------------------------------------------------------------- */

static void server_line(const char *line) {
    char id[ID_MAX];
    int timeout;
    if (sscanf(line, "RUN %31s %d", id, &timeout) == 2) {
        run_job(id, timeout, rest_after(line, 3));
    } else if (sscanf(line, "CANCEL %31s", id) == 1) {
        slot_t *s = slot_by_id(id);
        if (s != NULL && !s->reaped) {
            printf("job %s cancelled, killing group %d\n", id, (int)s->pgid);
            kill_job(s, R_CANCEL);
        }
    }
}

/* One read() per poll() readiness, then every whole line in the buffer. */
static void on_server(void) {
    ssize_t r = read(server_fd, in + in_len, sizeof in - in_len);
    if (r < 0 && errno == EINTR) return;
    if (r <= 0) {
        printf("worker: server closed the connection\n");
        close(server_fd);
        server_fd = -1;
        stop = 1;
        return;
    }
    in_len += (size_t)r;

    char *nl;
    while ((nl = memchr(in, '\n', in_len)) != NULL) {
        *nl = '\0';
        server_line(in);
        size_t used = (size_t)(nl - in) + 1;
        memmove(in, in + used, in_len - used);
        in_len -= used;
    }
    if (in_len == sizeof in) in_len = 0;   /* a line this long is garbage */
}

/* ---------------------------------------------------------------------------
   Shutting down on SIGTERM: kill, reap, report, leave — within 2 seconds,
   whether or not the server is still there.
   ------------------------------------------------------------------------- */

static void shut_down(void) {
    int n = 0;
    for (int i = 0; i < K; i++)
        if (slots[i].used && !slots[i].reaped) { kill_job(&slots[i], R_NONE); n++; }
    printf("worker: shutting down, killed %d running job(s)\n", n);

    /* Everything is SIGKILLed, so the exits and the EOFs come at once. */
    long give_up = now_ms() + 1500;
    for (;;) {
        reap();
        int busy = 0;
        for (int i = 0; i < K; i++) {
            slot_t *s = &slots[i];
            if (!s->used) continue;
            if (s->out_fd >= 0) drain(s);
            if (!s->reaped || s->out_fd >= 0) busy = 1;
        }
        report_finished();
        if (!busy || now_ms() > give_up) break;
        usleep(20 * 1000);
    }
    /* Anything still there after the deadline: close its pipe and reap it
       with a blocking wait — it has been SIGKILLed, it cannot take long. */
    for (int i = 0; i < K; i++) {
        slot_t *s = &slots[i];
        if (!s->used) continue;
        if (s->out_fd >= 0) close(s->out_fd);
        if (!s->reaped) waitpid(s->pid, NULL, 0);
        free(s->out);
        s->used = 0;
    }
    if (server_fd >= 0) {
        write_line(server_fd, "GOODBYE");
        close(server_fd);
    }
}

/* ---------------------------------------------------------------------------
   main
   ------------------------------------------------------------------------- */

int main(int argc, char *argv[]) {
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "usage: %s <server-host> <server-port> [K]\n", argv[0]);
        return 1;
    }
    const char *host = argv[1];
    int port = atoi(argv[2]);
    if (argc == 4) K = atoi(argv[3]);
    if (K < 1 || K > MAX_K) {
        fprintf(stderr, "worker: K must be between 1 and %d\n", MAX_K);
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 0; i < MAX_K; i++) slots[i].out_fd = -1;

    if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) < 0) { perror("pipe2"); return 1; }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_chld;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
    sa.sa_handler = on_term;
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    server_fd = client_connect(host, port);
    fcntl(server_fd, F_SETFD, FD_CLOEXEC);      /* jobs never inherit it */
    struct timeval tv = { 1, 0 };               /* a dead server cannot hang us */
    setsockopt(server_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    WRITE_LINEF(server_fd, "HELLO %d", K);
    printf("worker: connected to %s:%d, K=%d\n", host, port, K);

    while (!stop) {
        struct pollfd pfd[2 + MAX_K];
        slot_t       *of[2 + MAX_K];
        int n = 0;
        pfd[n].fd = server_fd; pfd[n].events = POLLIN; of[n++] = NULL;
        pfd[n].fd = wake[0];   pfd[n].events = POLLIN; of[n++] = NULL;
        for (int i = 0; i < K; i++) {
            if (!slots[i].used || slots[i].out_fd < 0) continue;
            pfd[n].fd = slots[i].out_fd; pfd[n].events = POLLIN; of[n++] = &slots[i];
        }

        /* Sleep no longer than the nearest timeout. */
        long t = now_ms(), wait = TICK_MS;
        for (int i = 0; i < K; i++)
            if (slots[i].used && !slots[i].killed && slots[i].deadline_ms - t < wait)
                wait = slots[i].deadline_ms - t;
        if (wait < 0) wait = 0;

        if (poll(pfd, (nfds_t)n, (int)wait) < 0 && errno != EINTR) {
            perror("poll");
            break;
        }

        if (pfd[1].revents & POLLIN) {          /* a signal poked us */
            char b[64];
            while (read(wake[0], b, sizeof b) > 0) { }
        }
        reap();
        for (int k = 2; k < n; k++)
            if (pfd[k].revents & (POLLIN | POLLHUP | POLLERR)) drain(of[k]);
        if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) on_server();
        check_timeouts();
        report_finished();
    }

    shut_down();
    printf("worker: exited\n");
    return 0;
}
