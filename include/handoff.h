#ifndef HANDOFF_H
#define HANDOFF_H

#include "tools.h"
#include <stddef.h>

/*
 * What one agent writes and another one reads, or a person.
 *
 * It goes through a file, <agent_dir>/_output.txt, and every reader used to
 * have a buffer of its own size: 8 KB here, 4 KB there. Whatever did not fit
 * was dropped without a word, so a reviewer complained about an ending that
 * was missing and a marker on the last line was never seen.
 */

/* What each agent before a node may pass to it: as much as an agent can answer.
   With three of them, each has this much. */
#define HANDOFF_MAX TOOL_RESULT_MAX

/* Where a marker is looked for. A worker can print without end. */
#define HANDOFF_SCAN_MAX (4 * 1024 * 1024)

/*
 * Reads a file, at most `max` bytes of it, never ending inside a character.
 * `total` receives the size of the whole file: the text was cut when it is
 * larger than strlen of the result. Returns an allocated string, or NULL when
 * there is no such file.
 */
char *handoff_read(const char *path, size_t max, size_t *total);

/*
 * Why an agent has no answer, in <agent_dir>/_error.txt: it runs in a process of
 * its own, and an exit code cannot say it. Reading gives "" when there is none.
 */
void handoff_write_error(const char *agent_dir, const char *why);
void handoff_read_error(const char *agent_dir, char *out, size_t out_size);

/* Deletes what an earlier run left: the answer and the error. */
void handoff_clear(const char *agent_dir);

/* Shortens a string to at most `max` bytes, never inside a character. */
void handoff_cut(char *text, size_t max);

/* A string that grows. Start it with {0}; free(s->data) at the end. */
typedef struct {
    char  *data;
    size_t len, cap;
} text_t;

/* printf at the end of it. Returns 0 when there is no memory; what was there
   before stays. */
int text_add(text_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#endif
