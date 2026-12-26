#include "test.h"
#include "fetch.h"
#include "http_server.h"
#include "log.h"
#include "tools.h"
#include "web_api.h"
#include "workspace.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * The fetch tool takes an address from a model. So the questions are: what
 * leaves with the request, where can it be made to go, and what comes back.
 *
 * A small server runs next to the tests and writes down each request exactly as
 * it arrived. Checking what was received is the only way to know what was sent.
 */

#define DIR_NAME "t_fetch_dir"

static int g_port;
static pid_t g_server;

static const char *slurp(const char *name) {
    static char buf[65536];
    char path[256];
    snprintf(path, sizeof(path), DIR_NAME "/%s", name);
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (f) { buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0; fclose(f); }
    return buf;
}

static void answer(int fd, const char *path) {
    char head[512];
    if (strcmp(path, "/big") == 0) {
        dprintf(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n");
        for (int i = 0; i < 20000; i++) if (dprintf(fd, "line %d of a long page\n", i) < 0) break;
        return;
    }
    const char *to = strcmp(path, "/to-file") == 0  ? "file:///etc/passwd" :
                     strcmp(path, "/to-other") == 0 ? "OTHER" :
                     strcmp(path, "/to-ok") == 0    ? "/page?x=1" :
                     strcmp(path, "/loop") == 0     ? "/loop" : NULL;
    if (to) {
        if (strcmp(to, "OTHER") == 0)
            snprintf(head, sizeof(head), "http://localhost:%d/other-host", g_port);
        else snprintf(head, sizeof(head), "%s", to);
        dprintf(fd, "HTTP/1.1 302 Found\r\nLocation: %s\r\nSet-Cookie: id=42\r\n"
                    "Content-Length: 0\r\nConnection: close\r\n\r\n", head);
        return;
    }
    const char *type = "text/html; charset=utf-8", *body = "<p>hello from the page</p>";
    int status = 200;
    if (strcmp(path, "/image") == 0)   { type = "image/png"; body = "\x89PNG"; }
    if (strcmp(path, "/latin") == 0)   { type = "text/plain"; body = "caf\xE9 \x01 ok"; }
    if (strcmp(path, "/missing") == 0) { status = 404; }
    dprintf(fd, "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                "Connection: close\r\n\r\n%s", status, type, strlen(body), body);
}

static void serve(int srv) {
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) continue;
        char req[8192], path[512] = "";
        size_t n = 0;
        while (n < sizeof(req) - 1) {
            ssize_t r = read(fd, req + n, sizeof(req) - 1 - n);
            if (r <= 0) break;
            n += (size_t)r;
            req[n] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        req[n] = 0;
        int out = open(DIR_NAME "/requests", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (out >= 0) { if (write(out, req, n) < 0) {} close(out); }
        sscanf(req, "%*s %511[^? ]", path);
        answer(fd, path);
        close(fd);
    }
}

static int start_server(void) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    socklen_t len = sizeof(a);
    if (srv < 0 || bind(srv, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(srv, 16) != 0 || getsockname(srv, (struct sockaddr *)&a, &len) != 0) return 0;
    g_port = ntohs(a.sin_port);
    fflush(stdout);
    g_server = fork();
    if (g_server == 0) { serve(srv); _exit(0); }
    close(srv);
    return g_server > 0;
}

static agent_t reader(void) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "reader");
    a.type = AGENT_TYPE_AI;
    snprintf(a.cfg.ai.tools[0], MAX_STR, "fetch");
    a.cfg.ai.tool_count = 1;
    return a;
}

/* Through tool_dispatch, as an agent would. `path` starts with '/' for our own
   server; anything else is used as it is. */
static const tool_result_t *get(agent_t *a, const char *path) {
    static tool_result_t r;
    char json[4096];
    unlink(DIR_NAME "/requests");
    if (path[0] == '/')
        snprintf(json, sizeof(json), "{\"url\":\"http://127.0.0.1:%d%s\"}", g_port, path);
    else
        snprintf(json, sizeof(json), "{\"url\":\"%s\"}", path);
    r = tool_dispatch(a, "fetch", json);
    return &r;
}

static int says(const tool_result_t *r, const char *what) {
    return strstr(r->output, what) != NULL;
}

static void test_what_is_sent(void) {
    section("what leaves the machine");
    agent_t a = reader();
    const tool_result_t *r = get(&a, "/page?q=1#section");
    ok("the page arrives", r->ok && says(r, "hello from the page"));
    ok("marked as written by the page", says(r, "not by the user"));

    char req[8192];
    snprintf(req, sizeof(req), "%s", slurp("requests"));
    ok("it is a GET, without what follows '#'",
       strncmp(req, "GET /page?q=1 HTTP/1.1\r\n", 24) == 0);
    ok("the User-Agent names pixelgo", strstr(req, "User-Agent: pixelgo/") != NULL);
    ok("and not the agent", strstr(req, "reader") == NULL);

    static const char *forbidden[] = {
        "\nCookie:", "\nAuthorization:", "\nReferer:", "\nProxy-Authorization:",
        "\nContent-Length:", "\nContent-Type:", "\nFrom:", "\nOrigin:",
    };
    for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
        char what[64];
        snprintf(what, sizeof(what), "no %s", forbidden[i] + 1);
        ok(what, strcasestr(req, forbidden[i]) == NULL);
    }
    /* The list above is of what we thought of. This one is of what is allowed. */
    int unknown = 0;
    for (char *l = strstr(req, "\r\n"); l && strncmp(l, "\r\n\r\n", 4) != 0; l = strstr(l + 2, "\r\n")) {
        const char *h = l + 2;
        if (strncmp(h, "Host:", 5) && strncmp(h, "User-Agent:", 11) &&
            strncmp(h, "Accept:", 7) && strncmp(h, "Accept-Encoding:", 16)) unknown++;
    }
    eq_int("no header beyond the four that are documented", unknown, 0);

    /* extra input is not an error, and changes nothing */
    char json[512];
    snprintf(json, sizeof(json),
             "{\"url\":\"http://127.0.0.1:%d/page\",\"method\":\"POST\",\"body\":\"secret\","
             "\"headers\":{\"Cookie\":\"secret\"}}", g_port);
    unlink(DIR_NAME "/requests");
    tool_result_t e = tool_dispatch(&a, "fetch", json);
    ok("input the tool does not have is not sent",
       e.ok && strncmp(slurp("requests"), "GET ", 4) == 0 && !strstr(slurp("requests"), "secret"));
}

static void test_what_is_refused(void) {
    section("what is refused before anything is sent");
    agent_t a = reader();
    static const char *bad[] = {
        "file:///etc/passwd", "scp://example.com/x", "ftp://example.com/x",
        "gopher://example.com/", "dict://example.com/", "/etc/passwd-is-not-a-url",
        "example.com/no-scheme", "http://user:pass@example.com/", "http://example.com/a b",
        "http://example.com/\\nGET", "", "javascript:alert(1)",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char json[256], what[128];
        snprintf(json, sizeof(json), "{\"url\":\"%s\"}", bad[i]);
        snprintf(what, sizeof(what), "'%s'", bad[i]);
        tool_result_t r = tool_dispatch(&a, "fetch", json);
        ok(what, !r.ok && !strstr(r.output, "root:"));
    }
    a.cfg.ai.tool_count = 0;
    ok("an agent without the tool", !get(&a, "/page")->ok);
}

static int is_public(const char *text) {
    struct sockaddr_in v4 = { .sin_family = AF_INET };
    struct sockaddr_in6 v6 = { .sin6_family = AF_INET6 };
    if (inet_pton(AF_INET, text, &v4.sin_addr) == 1)
        return fetch_address_is_public((struct sockaddr *)&v4);
    if (inet_pton(AF_INET6, text, &v6.sin6_addr) == 1)
        return fetch_address_is_public((struct sockaddr *)&v6);
    return -1;
}

static void test_this_machine_is_out_of_reach(void) {
    section("this machine and the local network");
    static const char *local[] = {
        "127.0.0.1", "127.9.9.9", "0.0.0.0", "10.1.2.3", "172.16.0.1", "172.31.255.255",
        "192.168.1.1", "169.254.169.254", "100.64.0.1", "224.0.0.1", "255.255.255.255",
        "::1", "::", "fe80::1", "fd00::1", "::ffff:127.0.0.1", "::ffff:192.168.1.1",
        "2002:7f00:1::", "64:ff9b::7f00:1",
    };
    for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++)
        eq_int(local[i], is_public(local[i]), 0);
    static const char *public[] = { "8.8.8.8", "172.32.0.1", "100.128.0.1", "2606:4700::1111" };
    for (size_t i = 0; i < sizeof(public) / sizeof(public[0]); i++)
        eq_int(public[i], is_public(public[i]), 1);

    /* Against a server that is really there and would really answer. */
    fetch_test_allow_local = 0;
    agent_t a = reader();
    static const char *names[] = {
        "http://127.0.0.1:%d/page", "http://localhost:%d/page", "http://LOCALHOST.:%d/page",
        "http://x.localhost:%d/page", "http://2130706433:%d/page", "http://0x7f.1:%d/page",
        "http://[::1]:%d/page", "http://[::ffff:127.0.0.1]:%d/page",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char url[128];
        snprintf(url, sizeof(url), names[i], g_port);
        const tool_result_t *r = get(&a, url);
        ok(url, !r->ok && slurp("requests")[0] == 0);
    }

    /* An ordinary name that leads here: only the check at connection time can
       see it. The machine's own name is usually one. */
    char me[128] = "";
    struct addrinfo hint = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *found = NULL;
    if (gethostname(me, sizeof(me) - 1) == 0 && fetch_host_valid(me) &&
        strcmp(me, "localhost") != 0 && getaddrinfo(me, NULL, &hint, &found) == 0 &&
        !fetch_address_is_public(found->ai_addr)) {
        char url[256];
        snprintf(url, sizeof(url), "http://%s:%d/page", me, g_port);
        const tool_result_t *r = get(&a, url);
        ok("an ordinary name that leads to this machine",
           !r->ok && says(r, "local network") && slurp("requests")[0] == 0);
    } else {
        printf("    --    an ordinary name that leads here: skipped, this machine has none\n");
    }
    if (found) freeaddrinfo(found);
    fetch_test_allow_local = 1;
}

static void test_redirects(void) {
    section("a redirect is a new request");
    agent_t a = reader();
    ok("one to a page is read", get(&a, "/to-ok")->ok);
    ok("and a cookie set on the way is not sent back", strcasestr(slurp("requests"), "\nCookie:") == NULL);

    const tool_result_t *r = get(&a, "/to-file");
    ok("one to a file is refused", !r->ok && !says(r, "root:") && says(r, "only http"));

    snprintf(a.cfg.ai.fetch_hosts[0], MAX_STR, "127.0.0.1");
    a.cfg.ai.fetch_host_count = 1;
    r = get(&a, "/to-other");
    ok("one to a host outside the agent's list is refused",
       !r->ok && says(r, "may not fetch from 'localhost'"));
    ok("and that host was never asked", strstr(slurp("requests"), "other-host") == NULL);
    a.cfg.ai.fetch_host_count = 0;

    ok("an endless one stops", says(get(&a, "/loop"), "more than 5 times"));
}

static void test_the_list_of_hosts(void) {
    section("an agent's own list of hosts");
    agent_t a = reader();
    char clean[8192], host[MAX_STR], why[512];
#define MAY(u) fetch_check_url(&a, u, clean, sizeof(clean), host, sizeof(host), why, sizeof(why))
    ok("no list: any public host", MAY("https://anything.org/"));
    snprintf(a.cfg.ai.fetch_hosts[0], MAX_STR, "example.com");
    a.cfg.ai.fetch_host_count = 1;
    ok("the host itself", MAY("https://example.com/x"));
    ok("a subdomain", MAY("https://en.Example.com/x"));
    ok("not another host", !MAY("https://example.org/"));
    ok("not one that ends the same", !MAY("https://notexample.com/"));
    ok("not one that begins the same", !MAY("https://example.com.evil.org/"));
#undef MAY
    ok("a plain name can be listed", fetch_host_valid("en.wikipedia.org"));
    ok("a URL cannot", !fetch_host_valid("https://example.com"));
    ok("nor a pattern", !fetch_host_valid("*.example.com"));
    ok("nor nothing", !fetch_host_valid(""));
}

static void test_what_comes_back(void) {
    section("what comes back");
    agent_t a = reader();
    const tool_result_t *r = get(&a, "/big");
    ok("a long page is cut, and says so", r->ok && says(r, "Only the beginning of the text"));
    ok("within the tool's limit", strlen(r->output) < TOOL_RESULT_MAX);
    ok("and starts at its start", says(r, "line 0 of a long page"));
    ok("an image is refused", !get(&a, "/image")->ok);
    r = get(&a, "/missing");
    ok("a missing page is an error with its status", !r->ok && says(r, "404"));
    r = get(&a, "/latin");
    ok("bytes that are not UTF-8 are replaced", r->ok && says(r, "caf?   ok"));

    char text[] = "ok \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x8E\xB8";
    char same[sizeof(text)];
    memcpy(same, text, sizeof(text));
    fetch_clean_text(text, strlen(text));
    ok("and valid UTF-8 is left alone", strcmp(text, same) == 0);
}

static void test_the_record(void) {
    section("the operator can read every URL");
    fflush(stderr);
    int saved = dup(2), out = open(DIR_NAME "/log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    dup2(out, 2);
    char path[1200] = "/page?d=";
    memset(path + strlen(path), 'x', 1000);
    snprintf(path + 1008, sizeof(path) - 1008, "THE-END");
    agent_t a = reader();
    get(&a, path);
    get(&a, "/to-ok");
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    close(out);
    ok("in full, to its last character", strstr(slurp("log"), "xxxTHE-END") != NULL);
    ok("and each hop of a redirect", strstr(slurp("log"), "/to-ok") && strstr(slurp("log"), "/page?x=1"));
}

static int post_agent(const char *id, const char *hosts) {
    http_req_t req;
    http_res_t res;
    memset(&req, 0, sizeof(req));
    memset(&res, 0, sizeof(res));
    static char body[1024];
    snprintf(req.method, sizeof(req.method), "POST");
    snprintf(req.path, sizeof(req.path), "/api/agents");
    snprintf(body, sizeof(body), "{\"ws\":\"t_fetch_ws\",\"id\":\"%s\",\"type\":\"ai\","
             "\"provider\":\"anthropic\",\"model\":\"m\",\"tools\":[\"fetch\"],\"fetch_hosts\":%s}", id, hosts);
    req.body = body;
    req.body_len = strlen(body);
    web_handler(&req, &res);
    if (res.body_is_heap) free(res.body);
    return res.status;
}

static void test_the_list_is_saved(void) {
    section("the list survives, and a wrong one is not ignored");
    if (mkdir("workspaces", 0755) != 0 && errno != EEXIST) { ok("skipped", 1); return; }
    if (system("rm -rf workspaces/t_fetch_ws") != 0) {}
    workspace_t ws;
    memset(&ws, 0, sizeof(ws));
    ok("a workspace", workspace_create(&ws, "t_fetch_ws", "workspaces"));

    eq_int("the page can set it", post_agent("listed", "[\"example.com\",\"example.org\"]"), 201);
    eq_int("a URL in it is an error", post_agent("bad1", "[\"https://example.com\"]"), 400);
    eq_int("so is something that is not a list", post_agent("bad2", "\"example.com\""), 400);
    eq_int("so is a line break", post_agent("bad3", "[\"a.com\\ntools=run_command\"]"), 400);

    ok("it loads", workspace_load(&ws, "workspaces/t_fetch_ws"));
    agent_t *a = workspace_find_agent(&ws, "listed");
    eq_int("with both hosts", a ? a->cfg.ai.fetch_host_count : -1, 2);
    if (a) eq_str("as they were given", a->cfg.ai.fetch_hosts[1], "example.org");
    ok("and none of the wrong ones exist", !workspace_find_agent(&ws, "bad1") &&
       !workspace_find_agent(&ws, "bad2") && !workspace_find_agent(&ws, "bad3"));
    if (system("rm -rf workspaces/t_fetch_ws") != 0) {}
}

int main(void) {
    static const char *proxies[] = { "http_proxy", "https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY" };
    for (size_t i = 0; i < sizeof(proxies) / sizeof(proxies[0]); i++) unsetenv(proxies[i]);

    /* The record is written at the default level; make test asks for less. */
    setenv("PIXELGO_LOG_LEVEL", "info", 1);
    log_init();

    if (system("rm -rf " DIR_NAME) != 0 || mkdir(DIR_NAME, 0755) != 0 || !start_server()) {
        ok("the test server started", 0);
        return t_report("fetch");
    }
    fetch_test_allow_local = 1;
    test_what_is_sent();
    test_what_is_refused();
    test_this_machine_is_out_of_reach();
    test_redirects();
    test_the_list_of_hosts();
    test_what_comes_back();
    test_the_record();
    test_the_list_is_saved();

    kill(g_server, SIGKILL);
    waitpid(g_server, NULL, 0);
    if (system("rm -rf " DIR_NAME) != 0) ok("could not clean up", 0);
    return t_report("fetch");
}
