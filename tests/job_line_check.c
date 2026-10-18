/* tests/job_line_check.c — design rule 2: a job record can be written out as
   one line of text and read back. Nothing persists jobs yet (that is Phase 2),
   but the round trip must already be exact.

   gcc -Wall -Isrc -o /tmp/jlc tests/job_line_check.c src/job.c && /tmp/jlc   */
#include <stdio.h>
#include <string.h>
#include "job.h"

int main(void) {
    const char *cmd = "grep -c \"a b\" 'file one.txt' | sort -r > out; exit 3";
    job_t *j = job_new(cmd, 42, 7);
    job_set_state(j, J_DONE, 3);

    char line[LINE_MAX_];
    job_to_line(j, line, sizeof line);
    printf("line: %s\n", line);
    if (strchr(line, '\n') != NULL) { puts("FAIL: more than one line"); return 1; }

    job_t back;
    if (job_from_line(line, &back) < 0) { puts("FAIL: did not parse"); return 1; }

    int same = strcmp(back.id, j->id) == 0 && strcmp(back.cmd, j->cmd) == 0
            && back.state == j->state && back.code == j->code
            && back.timeout == j->timeout && back.priority == j->priority
            && back.queued_at == j->queued_at;
    puts(same ? "PASS: the record survives the round trip" : "FAIL: fields differ");
    return same ? 0 : 1;
}
