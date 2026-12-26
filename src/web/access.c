#include "access.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif

#define CODE_BYTES 24                    /* 192 bits */
#define CODE_CHARS (CODE_BYTES * 2)

static char g_code[CODE_CHARS + 1];
static char g_link_file[PATH_MAX];       /* "" = nothing was written */
static int  g_announced = 0;

/* A memset the compiler may not drop because the memory is not read again. */
static void erase(void *p, size_t n) {
    volatile unsigned char *b = p;
    while (n--) *b++ = 0;
}

/* From here on, other processes of this user cannot read our memory or our
   environment. Every process we fork inherits it; a command an agent runs does
   not, because exec resets it - so an agent's `gcc` behaves as it always did. */
static void hide_memory(void) {
#ifdef __linux__
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
        LOG_W("access: PR_SET_DUMPABLE failed: %s", strerror(errno));
#endif
}

int access_init(void) {
    unsigned char raw[CODE_BYTES];

    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, raw, sizeof(raw));
    close(fd);
    if (n != (ssize_t)sizeof(raw)) return -1;

    hide_memory();
    for (int i = 0; i < CODE_BYTES; i++)
        snprintf(g_code + i * 2, 3, "%02x", raw[i]);
    erase(raw, sizeof(raw));
    return 0;
}

/* Where a service may keep something for as long as it runs. systemd sets the
   first for a unit with RuntimeDirectory=, the second for a login session. */
static int link_path(char *dir, size_t dir_size, char *file, size_t file_size) {
    const char *own = getenv("RUNTIME_DIRECTORY");
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int n;

    if (own && own[0] == '/')      n = snprintf(dir, dir_size, "%s", own);
    else if (xdg && xdg[0] == '/') n = snprintf(dir, dir_size, "%s/pixelgo", xdg);
    else return 0;
    if (n < 0 || (size_t)n >= dir_size) return 0;

    n = snprintf(file, file_size, "%s/link", dir);
    return n > 0 && (size_t)n < file_size;
}

static int write_link(int port) {
    char dir[PATH_MAX], file[PATH_MAX];
    if (!link_path(dir, sizeof(dir), file, sizeof(file))) {
        fprintf(stderr,
                "There is no terminal to show the access link on, and neither\n"
                "RUNTIME_DIRECTORY nor XDG_RUNTIME_DIR says where to put it.\n"
                "Start pixelgo from a terminal, or set one of them.\n");
        return -1;
    }
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
        fprintf(stderr, "Cannot create '%s': %s\n", dir, strerror(errno));
        return -1;
    }

    /* A new file every time: an old one could have been left with other
       permissions, or be a link to somewhere else. */
    unlink(file);
    int fd = open(file, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        fprintf(stderr, "Cannot write '%s': %s\n", file, strerror(errno));
        return -1;
    }
    fchmod(fd, 0600);   /* whatever the umask is */
    dprintf(fd, "http://127.0.0.1:%d/#code=%s\n", port, g_code);
    close(fd);

    snprintf(g_link_file, sizeof(g_link_file), "%s", file);
    return 0;
}

int access_announce(int port) {
    if (g_announced) return 0;

    if (isatty(STDOUT_FILENO)) {
        /* dprintf for the link: printf would leave it in the output buffer,
           which every process we fork gets a copy of. */
        printf("\n  Web interface, open this link:\n");
        fflush(stdout);
        dprintf(STDOUT_FILENO, "  http://127.0.0.1:%d/#code=%s\n", port, g_code);
        printf("  It works until the server stops. The next start prints a new one.\n");
    } else {
        if (write_link(port) != 0) return -1;
        printf("\n  Web interface: http://127.0.0.1:%d\n", port);
        printf("  For the link that opens it: pixelgo serve link\n");
    }
    fflush(stdout);
    g_announced = 1;
    return 0;
}

/* Takes the same time whatever the first wrong character is. */
static int same_code(const char *given) {
    if (strlen(given) != CODE_CHARS) return 0;
    unsigned char diff = 0;
    for (int i = 0; i < CODE_CHARS; i++)
        diff |= (unsigned char)(given[i] ^ g_code[i]);
    return diff == 0;
}

int access_allowed(const http_req_t *req) {
    /* A list of what is open, not of what is closed: a route added later is
       closed until somebody decides otherwise. */
    static const char *open_paths[] = { "/", "/index.html", "/healthz", "/readyz" };
    for (size_t i = 0; i < sizeof(open_paths) / sizeof(open_paths[0]); i++)
        if (strcmp(req->path, open_paths[i]) == 0) return 1;

    if (!g_code[0]) return 0;
    if (strncmp(req->authorization, "Bearer ", 7) != 0) return 0;
    return same_code(req->authorization + 7);
}

void access_forget(http_req_t *req) {
    erase(g_code, sizeof(g_code));
    if (req) erase(req->authorization, sizeof(req->authorization));
}

void access_shutdown(void) {
    if (g_link_file[0]) unlink(g_link_file);
    g_link_file[0] = 0;
    erase(g_code, sizeof(g_code));
}

int access_print_link(void) {
    char dir[PATH_MAX], file[PATH_MAX], line[256];
    FILE *f = NULL;

    if (link_path(dir, sizeof(dir), file, sizeof(file))) f = fopen(file, "r");
    if (!f || !fgets(line, sizeof(line), f)) {
        if (f) fclose(f);
        fprintf(stderr,
                "No link to show. A server started from a terminal printed its link\n"
                "there and keeps it nowhere else: if it is lost, restart the server.\n");
        return -1;
    }
    fclose(f);
    printf("%s", line);
    return 0;
}
