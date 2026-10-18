/* client.c — one request, one answer, exit.

   ./client <server-host> <server-port> submit "<command>" <timeout> [priority]
   ./client <server-host> <server-port> status <id>
   ./client <server-host> <server-port> cancel <id>
   ./client <server-host> <server-port> fetch  <id>

   The assistant's script compares the FIRST line this program prints and its
   exit code, so both are exactly what the contract says, and nothing more:

     submit  ->  T5-7                                          exit 0
     status  ->  T5-7 RUNNING   (or QUEUED, DONE 0, ...)       exit 0
     cancel  ->  T5-7 CANCELLED / T5-7 ALREADY FINISHED        exit 0 / 1
     fetch   ->  the output, byte for byte                     exit 0
                 (not finished: "T5-7 NOT FINISHED" on stderr) exit 1
     unknown id  ->  T5-99 UNKNOWN                             exit 2
     no server   ->  "client: cannot connect to h:p" on stderr exit 3   */
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "net.h"
#include "proto.h"

/* net.h's client_connect() exits with code 1 when it fails; the contract
   wants exit code 3 and this exact message, so the client connects itself. */
static int connect_or_fail(const char *host, const char *port) {
    struct addrinfo hints, *res, *a;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) == 0) {
        for (a = res; a != NULL; a = a->ai_next) {
            int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (fd < 0) continue;
            if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) {
                freeaddrinfo(res);
                return fd;
            }
            close(fd);
        }
        freeaddrinfo(res);
    }
    fprintf(stderr, "client: cannot connect to %s:%s\n", host, port);
    exit(3);
}

static void usage(const char *me) {
    fprintf(stderr,
        "usage: %s <host> <port> submit \"<command>\" <timeout> [priority]\n"
        "       %s <host> <port> status|cancel|fetch <id>\n", me, me);
    exit(1);
}

/* Is s a whole number in [lo, hi]? */
static int number_in(const char *s, int lo, int hi, int *out) {
    char *end;
    long v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0' || v < lo || v > hi) return 0;
    *out = (int)v;
    return 1;
}

int main(int argc, char *argv[]) {
    if (argc < 5) usage(argv[0]);
    const char *host = argv[1], *port = argv[2], *verb = argv[3];
    char req[LINE_MAX_];

    /* Build the request before connecting: a bad command line never
       touches the server. */
    if (strcmp(verb, "submit") == 0) {
        int timeout, prio = 0;
        if (argc < 6 || argc > 7) usage(argv[0]);
        if (!number_in(argv[5], 1, 1000000, &timeout)) {
            fprintf(stderr, "client: timeout must be a whole number of seconds, at least 1\n");
            return 1;
        }
        if (argc == 7 && !number_in(argv[6], 0, 9, &prio)) {
            fprintf(stderr, "client: priority must be 0..9\n");
            return 1;
        }
        if (strchr(argv[4], '\n') != NULL || argv[4][0] == '\0'
                || strlen(argv[4]) >= CMD_MAX) {
            fprintf(stderr, "client: the command must be one non-empty line\n");
            return 1;
        }
        snprintf(req, sizeof req, "SUBMIT %d %d %s", timeout, prio, argv[4]);
    } else if (strcmp(verb, "status") == 0 || strcmp(verb, "cancel") == 0
            || strcmp(verb, "fetch") == 0) {
        if (argc != 5 || strlen(argv[4]) >= ID_MAX) usage(argv[0]);
        const char *v = verb[0] == 's' ? "STATUS" : verb[0] == 'c' ? "CANCEL" : "FETCH";
        snprintf(req, sizeof req, "%s %s", v, argv[4]);
    } else {
        usage(argv[0]);
    }

    int fd = connect_or_fail(host, port);
    if (write_line(fd, req) < 0) {
        fprintf(stderr, "client: the server closed the connection\n");
        return 1;
    }

    /* read_line() from net.h reads one byte at a time, so it stops exactly
       at the '\n' and never eats the first byte of a fetch payload. */
    char reply[LINE_MAX_], id[ID_MAX];
    long n;
    if (read_line(fd, reply, sizeof reply) == 0) {
        fprintf(stderr, "client: no answer from the server\n");
        return 1;
    }

    if (sscanf(reply, "UNKNOWN %31s", id) == 1) {
        printf("%s UNKNOWN\n", id);
        return 2;
    }
    if (strncmp(reply, "ID ", 3) == 0) {
        printf("%s\n", reply + 3);
        return 0;
    }
    if (strncmp(reply, "STATE ", 6) == 0) {
        printf("%s\n", reply + 6);              /* "T5-7 DONE 0" */
        return 0;
    }
    if (sscanf(reply, "CANCELLED %31s", id) == 1) {
        printf("%s CANCELLED\n", id);
        return 0;
    }
    if (sscanf(reply, "ALREADY_FINISHED %31s", id) == 1) {
        printf("%s ALREADY FINISHED\n", id);
        return 1;
    }
    if (sscanf(reply, "NOTFINISHED %31s", id) == 1) {
        fprintf(stderr, "%s NOT FINISHED\n", id);
        return 1;
    }
    if (sscanf(reply, "OUTPUT %ld", &n) == 1 && n >= 0 && n <= OUT_MAX) {
        char *buf = malloc(n > 0 ? (size_t)n : 1);
        if (n > 0 && read_all(fd, buf, (size_t)n) < 0) {
            fprintf(stderr, "client: the output was cut short\n");
            return 1;
        }
        write_all(STDOUT_FILENO, buf, (size_t)n);  /* byte for byte, nothing added */
        free(buf);
        return 0;
    }

    fprintf(stderr, "client: %s\n", reply);     /* ERR ... from the server */
    return 1;
}
