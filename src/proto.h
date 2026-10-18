/* proto.h — what the three programs agree on: the team number, the sizes,
   the state names, and the two framing helpers.
   The messages themselves are listed in docs/PROTOCOL.md. */
#ifndef PROTO_H
#define PROTO_H

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Every job id this team issues starts with it: T5-1, T5-2, ... */
#define TEAM_NO 5

#define CMD_MAX     1024          /* longest shell command we accept        */
#define LINE_MAX_   2048          /* longest protocol line                  */
#define ID_MAX      32
#define OUT_MAX     (1 << 20)     /* 1 MiB of captured output per job       */

/* The six states a job can be in. The text in brackets is what the client
   prints, and what the assistant's script compares. */
typedef enum {
    J_QUEUED,          /* QUEUED                */
    J_RUNNING,         /* RUNNING               */
    J_DONE,            /* DONE <exit code>      */
    J_KILLED_TIMEOUT,  /* KILLED TIMEOUT        */
    J_KILLED_SIGNAL,   /* KILLED SIGNAL <n>     */
    J_CANCELLED        /* CANCELLED             */
} jstate;

/* --- the two framing helpers -------------------------------------------- */

/* Write all n bytes, however many writes it takes.
   Returns 0 on success, -1 if the other side went away. */
static inline int write_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* Read exactly n bytes — this is how a length-prefixed payload is read.
   Returns 0 on success, -1 on end of file or error. */
static inline int read_all(int fd, void *buf, size_t n) {
    char *p = buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

/* Send one line: the text, then '\n'. */
static inline int write_line(int fd, const char *s) {
    if (write_all(fd, s, strlen(s)) < 0) return -1;
    return write_all(fd, "\n", 1);
}

/* Send a printf-style line. */
#define WRITE_LINEF(fd, ...)                                  \
    do {                                                      \
        char line_[LINE_MAX_];                                \
        snprintf(line_, sizeof line_, __VA_ARGS__);           \
        write_line((fd), line_);                              \
    } while (0)

/* Skip n space-separated fields and return what is left of the line, with no
   leading spaces. This is how the command — which keeps its own spaces and
   quotes — is taken off the end of SUBMIT and RUN. */
static inline const char *rest_after(const char *line, int n) {
    const char *p = line;
    for (int i = 0; i < n; i++) {
        while (*p == ' ') p++;
        while (*p && *p != ' ') p++;
    }
    while (*p == ' ') p++;
    return p;
}

#endif /* PROTO_H */
