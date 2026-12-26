#include "test.h"
#include "access.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Only whoever has the link may give the server orders.
 *
 * Without a code, anything that could reach the port could create an agent and
 * choose what it runs - and that includes the agents. The tests start a real
 * server and speak to it over both of its doors, because a check that exists
 * and is not on the path of a request protects nothing.
 */

#define PORT 18781

static char g_dir[] = "/tmp/pixelgo_access_XXXXXX";
static char g_bin[4096];
static pid_t g_server = 0;

static const char *in_dir(const char *name) {
    static char p[512];
    snprintf(p, sizeof(p), "%s/%s", g_dir, name);
    return p;
}

static int read_file(const char *name, char *out, size_t size) {
    FILE *f = fopen(in_dir(name), "r");
    out[0] = 0;
    if (!f) return 0;
    size_t n = fread(out, 1, size - 1, f);
    out[n] = 0;
    fclose(f);
    return 1;
}

/* The code in the link the server left, "" if there is none. */
static const char *current_code(void) {
    static char line[512];
    if (!read_file("run/link", line, sizeof(line))) return "";
    line[strcspn(line, "\n")] = 0;
    char *c = strstr(line, "#code=");
    return c ? c + strlen("#code=") : "";
}

static int dial(int over_socket) {
    int fd;
    if (over_socket) {
        struct sockaddr_un a;
        memset(&a, 0, sizeof(a));
        a.sun_family = AF_UNIX;
        snprintf(a.sun_path, sizeof(a.sun_path), "%.100s", in_dir("api.sock"));
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) return fd;
    } else {
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(PORT);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) return fd;
    }
    if (fd >= 0) close(fd);
    return -1;
}

/* `header` is a whole header line, or "". Returns the status, or -1. */
static int ask(int over_socket, const char *method, const char *path,
               const char *header, const char *body) {
    int fd = dial(over_socket);
    if (fd < 0) return -1;
    char req[2048], res[256];
    int n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n%s"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     method, path, PORT, header, strlen(body), body);
    if (write(fd, req, (size_t)n) != n) { close(fd); return -1; }
    ssize_t got = read(fd, res, sizeof(res) - 1);
    close(fd);
    if (got <= 0) return -1;
    res[got] = 0;
    int status = -1;
    return sscanf(res, "HTTP/1.%*d %d", &status) == 1 ? status : -1;
}

static const char *with_code(const char *code) {
    static char h[256];
    snprintf(h, sizeof(h), "Authorization: Bearer %s\r\n", code);
    return h;
}

static pid_t spawn(int with_runtime_dir) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid != 0) return pid;

    if (chdir(g_dir) != 0) _exit(126);
    unsetenv("XDG_RUNTIME_DIR");
    unsetenv("RUNTIME_DIRECTORY");
    if (with_runtime_dir) setenv("RUNTIME_DIRECTORY", in_dir("run"), 1);
    setenv("PIXELGO_UNIX_SOCKET", in_dir("api.sock"), 1);
    setenv("PIXELGO_LOG_LEVEL", "debug", 1);
    int out = open("server.log", O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (out >= 0) { dup2(out, 1); dup2(out, 2); close(out); }
    char port[16];
    snprintf(port, sizeof(port), "%d", PORT);
    execl(g_bin, g_bin, "serve", port, (char *)NULL);
    _exit(127);
}

static int start_server(void) {
    g_server = spawn(1);
    for (int i = 0; i < 300; i++) {
        if (ask(0, "GET", "/healthz", "", "") == 200) return 1;
        usleep(10 * 1000);
    }
    return 0;
}

static void stop_server(void) {
    if (g_server <= 0) return;
    kill(g_server, SIGTERM);
    for (int i = 0; i < 300; i++) {
        if (waitpid(g_server, NULL, WNOHANG) == g_server) { g_server = 0; return; }
        usleep(10 * 1000);
    }
    kill(g_server, SIGKILL);
    waitpid(g_server, NULL, 0);
    g_server = 0;
}

static void test_nothing_without_the_code(void) {
    section("without the code, nothing");
    const char *names[] = { "over TCP", "over the unix socket" };
    for (int s = 0; s < 2; s++) {
        printf("    -- %s\n", names[s]);
        eq_int("reading is refused", ask(s, "GET", "/api/workspaces", "", ""), 401);
        eq_int("creating is refused",
               ask(s, "POST", "/api/workspaces", "", "{\"name\":\"intruder\"}"), 401);
        eq_int("a wrong code is refused",
               ask(s, "GET", "/api/workspaces",
                   with_code("000000000000000000000000000000000000000000000000"), ""), 401);
        eq_int("an empty code is refused",
               ask(s, "GET", "/api/workspaces", with_code(""), ""), 401);
        eq_int("a route that does not exist looks the same",
               ask(s, "GET", "/api/nope", "", ""), 401);
    }
    ok("and nothing was created", access(in_dir("workspaces/intruder"), F_OK) != 0);
}

static void test_what_stays_open(void) {
    section("the page and the health checks need no code");
    eq_int("the page", ask(0, "GET", "/", "", ""), 200);
    eq_int("healthz",  ask(0, "GET", "/healthz", "", ""), 200);
    ok("readyz answers", ask(0, "GET", "/readyz", "", "") != 401);
}

static void test_with_the_code(void) {
    section("with the code, everything works");
    const char *h = with_code(current_code());
    eq_int("creating a workspace", ask(0, "POST", "/api/workspaces", h, "{\"name\":\"mine\"}"), 201);
    eq_int("reading over TCP",     ask(0, "GET", "/api/workspaces", h, ""), 200);
    eq_int("and over the socket",  ask(1, "GET", "/api/workspaces", h, ""), 200);
}

static void test_where_the_code_is(void) {
    section("the code is in one place only");
    char code[128], log[65536];
    snprintf(code, sizeof(code), "%s", current_code());
    eq_int("it is long", (long)strlen(code), 48);

    struct stat st;
    ok("the link file exists", stat(in_dir("run/link"), &st) == 0);
    eq_int("and only its owner can read it", st.st_mode & 0777, 0600);

    ok("the log was written", read_file("server.log", log, sizeof(log)) && log[0]);
    ok("and does not contain the code", strstr(log, code) == NULL);
    read_file("pixelgo.pid", log, sizeof(log));
    ok("nor does the PID file", strstr(log, code) == NULL);

#ifdef __linux__
    if (geteuid() != 0) {
        char mem[64];
        snprintf(mem, sizeof(mem), "/proc/%d/mem", (int)g_server);
        int fd = open(mem, O_RDONLY);
        ok("another process of this user cannot read the server's memory", fd < 0);
        if (fd >= 0) close(fd);
    } else {
        printf("    --    memory check skipped: root can read everything\n");
    }
#endif
}

static void test_a_new_start_is_a_new_code(void) {
    section("a restart makes the old link useless");
    char old[128];
    snprintf(old, sizeof(old), "%s", current_code());
    stop_server();
    ok("the link file is gone when the server stops", access(in_dir("run/link"), F_OK) != 0);

    if (!start_server()) { ok("the server came up again", 0); return; }
    ok("the new code is different", strcmp(old, current_code()) != 0);
    eq_int("the old one is refused", ask(0, "GET", "/api/workspaces", with_code(old), ""), 401);
    eq_int("the new one works",
           ask(0, "GET", "/api/workspaces", with_code(current_code()), ""), 200);
    stop_server();
}

static void test_no_way_in_means_no_server(void) {
    section("with nowhere to show the link, it does not start");
    pid_t pid = spawn(0);
    int status = 0, done = 0;
    for (int i = 0; i < 300 && !done; i++) {
        done = waitpid(pid, &status, WNOHANG) == pid;
        if (!done) usleep(10 * 1000);
    }
    if (!done) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }
    ok("it exits with an error", done && WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

/* What a process does before it may become an agent. */
static void test_forgetting(void) {
    section("a process that forgot the code has none");
    http_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.path, sizeof(req.path), "/api/agents");
    snprintf(req.authorization, sizeof(req.authorization), "Bearer ");
    ok("before there is a code, the API is closed", !access_allowed(&req));

    snprintf(req.authorization, sizeof(req.authorization), "Bearer something");
    access_forget(&req);
    eq_str("the copy in the request is erased", req.authorization, "");
    ok("and the API stays closed", !access_allowed(&req));
}

int main(void) {
    if (!realpath("./pixelgo", g_bin)) {
        ok("./pixelgo exists - run make first", 0);
        return t_report("access");
    }
    if (!mkdtemp(g_dir)) { ok("a temporary directory", 0); return t_report("access"); }

    test_forgetting();
    if (start_server()) {
        test_nothing_without_the_code();
        test_what_stays_open();
        test_with_the_code();
        test_where_the_code_is();
        test_a_new_start_is_a_new_code();
    } else {
        ok("the server came up", 0);
        stop_server();
    }
    test_no_way_in_means_no_server();

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
    if (system(cmd) != 0) ok("could not clean up", 0);
    return t_report("access");
}
