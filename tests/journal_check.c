/* tests/journal_check.c — the journal without the network.

   Part 1 runs a few jobs through job_new() / job_set_state() into a fresh
   jobs.log, then "crashes" half way through writing one more line (a line
   with no '\n'). Part 2 is a brand-new process — the program execs itself,
   so the table in memory is empty — that replays the journal and checks:

     - a finished job keeps its final state           (DONE 3, KILLED SIGNAL 9, CANCELLED)
     - a RUNNING job is back in QUEUED                (and that change is journalled)
     - a QUEUED job is still QUEUED                   (the torn line is ignored)
     - the command survives byte for byte             (quotes, pipes, spaces)
     - new ids continue after the old ones            (T5-6, never T5-1 again)

   gcc -Wall -Isrc -o /tmp/jc tests/journal_check.c src/job.c && /tmp/jc   */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "job.h"

static const char *CMD = "grep -c \"a b\" 'file one.txt' | sort -r > x; exit 3";
static int fails = 0;

static void expect(const char *id, const char *want) {
    char got[64] = "(unknown)";
    job_t *j = job_find(id);
    if (j) job_state_text(j, got, sizeof got);
    int ok = strcmp(got, want) == 0;
    printf("%s  %s is \"%s\" (want \"%s\")\n", ok ? "PASS" : "FAIL", id, got, want);
    if (!ok) fails++;
}

static void check(int ok, const char *what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) fails++;
}

static int write_part(void) {
    if (job_journal_start("jobs.log") != 0) { puts("FAIL: not a fresh journal"); return 1; }
    job_t *a = job_new("echo a", 10, 0);          /* T5-1 */
    job_t *b = job_new(CMD, 42, 7);               /* T5-2 */
    job_new("sleep 1", 5, 2);                     /* T5-3 stays QUEUED */
    job_t *d = job_new("sleep 9", 20, 0);         /* T5-4 */
    job_t *e = job_new("sleep 8", 20, 0);         /* T5-5 */
    job_set_state(a, J_RUNNING, 0);
    job_set_state(a, J_DONE, 3);
    job_set_state(b, J_RUNNING, 0);
    job_set_state(d, J_RUNNING, 0);
    job_set_state(d, J_KILLED_SIGNAL, 9);
    job_set_state(e, J_CANCELLED, 0);
    job_journal_close();

    /* The server dies in the middle of a write: half a line, no '\n'. */
    int fd = open("jobs.log", O_WRONLY | O_APPEND);
    if (fd < 0 || write(fd, "STATE T5-3 DON", 14) != 14) { puts("FAIL: torn write"); return 1; }
    close(fd);
    return 0;
}

static int replay_part(void) {
    puts("---- a new server process replays jobs.log ----");
    check(job_journal_start("jobs.log") == 5, "five jobs restored");
    expect("T5-1", "DONE 3");
    expect("T5-2", "QUEUED");
    expect("T5-3", "QUEUED");
    expect("T5-4", "KILLED SIGNAL 9");
    expect("T5-5", "CANCELLED");

    job_t *b = job_find("T5-2");
    check(b && strcmp(b->cmd, CMD) == 0 && b->timeout == 42 && b->priority == 7,
          "T5-2 keeps its command, timeout and priority exactly");

    job_t *n = job_new("echo new", 10, 0);
    check(n && strcmp(n->id, "T5-6") == 0, "the next id is T5-6");
    job_journal_close();

    /* The torn half line is gone, and the requeue of T5-2 was journalled. */
    char text[8192] = "";
    FILE *f = fopen("jobs.log", "r");
    size_t len = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[len] = '\0';
    check(strstr(text, "DONSTATE") == NULL && strstr(text, "STATE T5-3 DON\n") == NULL,
          "the torn last line was cut off");
    check(strstr(text, "STATE T5-2 QUEUED") != NULL, "the requeue of T5-2 is in the journal");
    check(len > 0 && text[len - 1] == '\n', "the journal ends with a whole line");

    unlink("jobs.log");
    printf("%s\n", fails ? "SOME CHECKS FAILED" : "ALL CHECKS PASSED");
    return fails ? 1 : 0;
}

int main(int argc, char *argv[]) {
    if (argc == 2 && strcmp(argv[1], "replay") == 0)
        return replay_part();

    char dir[] = "/tmp/journal_check.XXXXXX";
    if (mkdtemp(dir) == NULL || chdir(dir) < 0) { perror("mkdtemp"); return 1; }
    if (write_part() != 0) return 1;
    fflush(stdout);
    execl("/proc/self/exe", argv[0], "replay", (char *)NULL);
    perror("exec");
    return 1;
}
