#include "handoff.h"
#include "log.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void handoff_cut(char *text, size_t max) {
    size_t len = strlen(text);
    if (len <= max) return;
    /* A byte 10xxxxxx continues a character. If the first one left out is such
       a byte, the character it belongs to goes as a whole. */
    while (max > 0 && ((unsigned char)text[max] & 0xC0) == 0x80) max--;
    text[max] = 0;
}

char *handoff_read(const char *path, size_t max, size_t *total) {
    if (total) *total = 0;
    FILE *f = fopen(path, "r");
    if (!f) return NULL;

    struct stat st;
    size_t size = fstat(fileno(f), &st) == 0 && st.st_size > 0 ? (size_t)st.st_size : 0;
    size_t want = size < max ? size : max;

    /* One more than is kept, so handoff_cut can see whether it is in the middle
       of a character. */
    char *text = malloc(want + 2);
    if (!text) { fclose(f); return NULL; }
    size_t n = fread(text, 1, want + 1, f);
    text[n] = 0;
    fclose(f);

    if (total) *total = size > n ? size : n;
    handoff_cut(text, max);
    return text;
}

int text_add(text_t *s, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return 0;

    size_t need = s->len + (size_t)n + 1;
    if (need > s->cap) {
        size_t cap = s->cap ? s->cap : 1024;
        while (cap < need) cap *= 2;
        char *bigger = realloc(s->data, cap);
        if (!bigger) return 0;
        s->data = bigger;
        s->cap = cap;
    }
    va_start(ap, fmt);
    vsnprintf(s->data + s->len, s->cap - s->len, fmt, ap);
    va_end(ap);
    s->len += (size_t)n;
    return 1;
}

static void error_path(const char *agent_dir, char *out, size_t out_size) {
    snprintf(out, out_size, "%s/_error.txt", agent_dir);
}

void handoff_write_error(const char *agent_dir, const char *why) {
    char path[MAX_PATH_LEN + 16];
    error_path(agent_dir, path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) { LOG_W("could not write %s", path); return; }
    fputs(why, f);
    fclose(f);
}

void handoff_read_error(const char *agent_dir, char *out, size_t out_size) {
    char path[MAX_PATH_LEN + 16];
    error_path(agent_dir, path, sizeof(path));
    char *why = handoff_read(path, out_size - 1, NULL);
    snprintf(out, out_size, "%s", why ? why : "");
    free(why);
}

void handoff_clear(const char *agent_dir) {
    char path[MAX_PATH_LEN + 16];
    snprintf(path, sizeof(path), "%s/_output.txt", agent_dir);
    remove(path);
    error_path(agent_dir, path, sizeof(path));
    remove(path);
}
