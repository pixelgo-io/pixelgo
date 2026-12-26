#include "credentials.h"
#include "log.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_path[PATH_MAX];   /* absolute, "" = there is no file */

void credentials_init(void) {
    char home_path[PATH_MAX] = "";
    const char *named = getenv("PIXELGO_CREDENTIALS_FILE");
    const char *home = getenv("HOME");
    if (home && home[0])
        snprintf(home_path, sizeof(home_path), "%s/.config/pixelgo/credentials.conf", home);

    g_path[0] = 0;
    if (named && named[0]) {
        /* Named and missing is a mistake, and not a reason to use another one. */
        if (!realpath(named, g_path)) {
            g_path[0] = 0;
            LOG_W("credentials: PIXELGO_CREDENTIALS_FILE='%s': %s", named, strerror(errno));
        }
        return;
    }
    if (realpath("credentials.conf", g_path)) return;
    if (home_path[0] && realpath(home_path, g_path)) return;
    g_path[0] = 0;
}

static void erase(void *p, size_t n) {
    volatile unsigned char *b = p;
    while (n--) *b++ = 0;
}

void credential_erase(credential_t *c) { erase(c, sizeof(*c)); }

/* The next word of *s, cut off with a NUL. */
static char *next_word(char **s) {
    while (isspace((unsigned char)**s)) (*s)++;
    char *w = *s;
    while (**s && !isspace((unsigned char)**s)) (*s)++;
    if (**s) *(*s)++ = 0;
    return w;
}

/* "Name: value", with a name made of what a header name may be made of. */
static int is_header(const char *h) {
    const char *p = h;
    while (isalnum((unsigned char)*p) || *p == '-' || *p == '_') p++;
    if (p == h || *p != ':') return 0;
    for (p++; *p; p++)
        if ((unsigned char)*p < ' ' && *p != '\t') return 0;
    return 1;
}

int credential_load(const char *name, const char *host, credential_t *out,
                    char *why, size_t why_size) {
    memset(out, 0, sizeof(*out));
    if (!g_path[0]) {
        snprintf(why, why_size, "there is no credentials file");
        return 0;
    }
    FILE *f = fopen(g_path, "r");
    struct stat st;
    if (!f || fstat(fileno(f), &st) != 0) {
        snprintf(why, why_size, "the credentials file cannot be read");
        if (f) fclose(f);
        return 0;
    }
    if (st.st_mode & 0077) {
        fclose(f);
        LOG_E("credentials: '%s' can be read by other users, not using it. "
              "Run: chmod 600 '%s'", g_path, g_path);
        snprintf(why, why_size, "the credentials file can be read by other users, "
                 "so it is not used (the operator has to run chmod 600 on it)");
        return 0;
    }

    char line[CREDENTIAL_HEADER_LEN + 600];
    int number = 0, known = 0, broken = 0;
    while (fgets(line, sizeof(line), f)) {
        number++;
        size_t len = strlen(line);
        if (len == sizeof(line) - 1 && line[len - 1] != '\n') broken = number;
        while (len && isspace((unsigned char)line[len - 1])) line[--len] = 0;

        char *rest = line;
        const char *n = next_word(&rest);
        if (!n[0] || n[0] == '#') continue;
        const char *h = next_word(&rest);
        while (isspace((unsigned char)*rest)) rest++;
        if (!h[0] || !is_header(rest) || strlen(rest) >= CREDENTIAL_HEADER_LEN) {
            /* The number and not the line: it may hold a value. */
            LOG_W("credentials: line %d is not 'name host Header: value', skipped", number);
            continue;
        }
        if (strcmp(n, name) != 0) continue;
        known = 1;
        if (strcasecmp(h, host) != 0) continue;
        if (out->count < CREDENTIAL_HEADERS_MAX)
            snprintf(out->header[out->count++], CREDENTIAL_HEADER_LEN, "%s", rest);
    }
    erase(line, sizeof(line));
    fclose(f);

    if (broken) {
        credential_erase(out);
        snprintf(why, why_size, "line %d of the credentials file is too long", broken);
        return 0;
    }
    if (out->count == 0) {
        snprintf(why, why_size, known ? "the credential '%.100s' is not for '%.200s'"
                                      : "there is no credential named '%.100s'", name, host);
        return 0;
    }
    return 1;
}

static void redact_one(char *text, const char *secret, size_t n) {
    if (n < 6) return;   /* too short to tell from ordinary text */
    for (char *p = text; (p = strstr(p, secret)) != NULL; p += n) memset(p, '*', n);
}

void credential_redact(const credential_t *c, char *text) {
    for (int i = 0; i < c->count; i++) {
        const char *v = strchr(c->header[i], ':') + 1;
        while (*v == ' ' || *v == '\t') v++;
        /* "Bearer abc": the part that matters may come back alone. And JSON may
           write a '/' as "\/". */
        const char *parts[2] = { v, strchr(v, ' ') ? strchr(v, ' ') + 1 : NULL };
        for (int k = 0; k < 2; k++) {
            if (!parts[k]) continue;
            redact_one(text, parts[k], strlen(parts[k]));
            char slashed[CREDENTIAL_HEADER_LEN * 2];
            size_t o = 0;
            for (const char *p = parts[k]; *p; p++) {
                if (*p == '/') slashed[o++] = '\\';
                slashed[o++] = *p;
            }
            slashed[o] = 0;
            if (o != strlen(parts[k])) redact_one(text, slashed, o);
            erase(slashed, sizeof(slashed));
        }
    }
}
