#include "test.h"
#include "credentials.h"
#include "http_server.h"
#include "log.h"
#include "send.h"
#include "tools.h"
#include "web_api.h"
#include "workspace.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * The send tool is the one through which something can leave on purpose. The
 * questions: can it reach a place nobody named, can the agent supply or read
 * back a credential, and is there a record that does not itself leak.
 *
 * A small server next to the tests writes down what arrives.
 */

#define DIR_NAME "t_send_dir"
#define TOKEN "tok/en-1234567890"

static int g_port;
static pid_t g_server;
static char g_host[64];

static const char *slurp(const char *name) {
    static char buf[65536];
    char path[256];
    snprintf(path, sizeof(path), DIR_NAME "/%s", name);
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (f) { buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0; fclose(f); }
    return buf;
}

static void serve(int srv) {
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) continue;
        static char req[65536];
        size_t n = 0;
        for (;;) {
            ssize_t r = read(fd, req + n, sizeof(req) - 1 - n);
            if (r <= 0) break;
            n += (size_t)r;
            req[n] = 0;
            char *end = strstr(req, "\r\n\r\n"), *cl = strcasestr(req, "\r\nContent-Length:");
            if (end && n >= (size_t)(end + 4 - req) + (cl ? (size_t)atol(cl + 17) : 0)) break;
        }
        req[n] = 0;
        int out = open(DIR_NAME "/requests", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (out >= 0) { if (write(out, req, n) < 0) {} close(out); }

        if (strstr(req, " /redirect ")) {
            dprintf(fd, "HTTP/1.1 307 X\r\nLocation: http://%s/elsewhere\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", g_host);
        } else if (strstr(req, " /refuse ")) {
            dprintf(fd, "HTTP/1.1 422 X\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{\"message\":\"title is required\"}");
        } else if (strstr(req, " /silent ")) {
            /* takes the data and never answers */
        } else if (strstr(req, " /long ")) {
            dprintf(fd, "HTTP/1.1 200 X\r\nConnection: close\r\n\r\n");
            for (int i = 0; i < 1000; i++) if (dprintf(fd, "%s ", TOKEN) < 0) break;
        } else {
            /* repeats the credential in every way it can */
            dprintf(fd, "HTTP/1.1 201 X\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
                        "{\"id\":7,\"you_sent\":\"Bearer " TOKEN "\",\"raw\":\"" TOKEN "\",\"php\":\"tok\\/en-1234567890\"}");
        }
        close(fd);
    }
}

static int start_server(void) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(a);
    if (srv < 0 || bind(srv, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(srv, 16) != 0 || getsockname(srv, (struct sockaddr *)&a, &len) != 0) return 0;
    g_port = ntohs(a.sin_port);
    snprintf(g_host, sizeof(g_host), "127.0.0.1:%d", g_port);
    fflush(stdout);
    g_server = fork();
    if (g_server == 0) { serve(srv); _exit(0); }
    close(srv);
    return g_server > 0;
}

static agent_t sender(void) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "sender");
    a.type = AGENT_TYPE_AI;
    snprintf(a.cfg.ai.tools[0], MAX_STR, "send");
    a.cfg.ai.tool_count = 1;
    snprintf(a.cfg.ai.send_hosts[0], MAX_STR, "%s", g_host);
    a.cfg.ai.send_host_count = 1;
    return a;
}

/* `rest` is more JSON after the url, starting with ',' or empty. */
static const tool_result_t *post(agent_t *a, const char *path, const char *rest) {
    static tool_result_t r;
    char json[8192];
    unlink(DIR_NAME "/requests");
    snprintf(json, sizeof(json), "{\"url\":\"%s%s%s\"%s}",
             path[0] == '/' ? "http://" : "", path[0] == '/' ? g_host : "", path, rest);
    r = tool_dispatch(a, "send", json);
    return &r;
}

static int says(const tool_result_t *r, const char *what) { return strstr(r->output, what) != NULL; }
static int arrived(const char *what) { return strstr(slurp("requests"), what) != NULL; }
static int nothing_arrived(void) { return slurp("requests")[0] == 0; }

static void test_it_sends(void) {
    section("what arrives");
    agent_t a = sender();
    const tool_result_t *r = post(&a, "/posts?x=1", ",\"json\":{\"title\":\"A \\\"B\\\"\",\"n\":1}");
    ok("JSON is accepted", r->ok && says(r, "Status: 201"));
    ok("as a POST", strncmp(slurp("requests"), "POST /posts?x=1 HTTP/1.1\r\n", 26) == 0);
    ok("with its type", arrived("Content-Type: application/json\r\n"));
    ok("and its data", arrived("\r\n\r\n{\"title\":\"A \\\"B\\\"\",\"n\":1}"));
    ok("without a credential nobody asked for", !strcasestr(slurp("requests"), "\nAuthorization:"));
    ok("the answer is marked as the server's", says(r, "written by the server"));
    post(&a, "/x", ",\"method\":\"PATCH\",\"body\":\"plain\"");
    ok("PATCH, and text", arrived("PATCH /x ") && arrived("text/plain") && arrived("\r\n\r\nplain"));
    post(&a, "/x", ",\"method\":\"PUT\"");
    ok("PUT", arrived("PUT /x "));
}

static void test_where(void) {
    section("only to a place somebody named");
    agent_t a = sender();
    a.cfg.ai.send_host_count = 0;
    ok("no list: nowhere", !post(&a, "/x", "")->ok && nothing_arrived());

    a = sender();
    static const char *others[] = {
        "https://example.com/", "http://127.0.0.1/x", "http://127.0.0.1:1/x", "http://localhost:%d/x",
        "file:///etc/passwd", "ftp://127.0.0.1:%d/x", "http://u:p@127.0.0.1:%d/x", "not a url", "",
    };
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        char url[128];
        snprintf(url, sizeof(url), others[i], g_port);
        ok(url[0] ? url : "(empty)", !post(&a, url, ",\"body\":\"x\"")->ok && nothing_arrived());
    }
    char clean[8192], host[300], why[512];
    int enc;
#define MAY(u) send_check_url(&a, u, clean, sizeof(clean), host, sizeof(host), &enc, why, sizeof(why))
    snprintf(a.cfg.ai.send_hosts[0], MAX_STR, "example.com");
    ok("the host itself", MAY("https://EXAMPLE.com/x") && enc);
    ok("written with its ordinary port", MAY("https://example.com:443/x"));
    ok("not a subdomain", !MAY("https://www.example.com/"));
    ok("not another port", !MAY("https://example.com:8443/"));
    ok("not one that only ends the same", !MAY("https://notexample.com/"));
#undef MAY
    a = sender();
    a.cfg.ai.tool_count = 0;
    ok("an agent without the tool", !post(&a, "/x", "")->ok && nothing_arrived());

    a = sender();
    const tool_result_t *r = post(&a, "/redirect", ",\"body\":\"private\"");
    ok("a redirect is an error", !r->ok && says(r, "redirect"));
    ok("and is not followed, also to a listed host", !arrived("/elsewhere"));
    ok("host and port are checked when they are listed", send_host_valid("localhost:8000") &&
       !send_host_valid("example.com:0") && !send_host_valid("example.com:99999") &&
       !send_host_valid("https://example.com") && !send_host_valid("example.com/path") && !send_host_valid(""));
}

static void write_credentials(mode_t mode) {
    char path[] = DIR_NAME "/credentials.conf";
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# test\nblog %s Authorization: Bearer %s\nblog %s X-Version: 3\n"
               "other example.com Authorization: Bearer other-secret\n"
               "bad %s not-a-header\n", g_host, TOKEN, g_host, g_host);
    fclose(f);
    chmod(path, mode);
    setenv("PIXELGO_CREDENTIALS_FILE", path, 1);
    credentials_init();
}

static void test_credentials(void) {
    section("a credential is used and never seen");
    agent_t a = sender();
    write_credentials(0600);
    const tool_result_t *r = post(&a, "/posts", ",\"json\":{},\"credential\":\"blog\"");
    ok("it is sent", r->ok && arrived("Authorization: Bearer " TOKEN "\r\n"));
    ok("with everything that belongs to it", arrived("X-Version: 3\r\n"));
    ok("the answer is there", says(r, "\"id\":7"));
    ok("but not the value, however the server repeats it", !says(r, "1234567890"));
    r = post(&a, "/long", ",\"credential\":\"blog\"");
    ok("nor a piece of it where a long answer is cut", r->ok && !says(r, "tok") && says(r, "left out"));

    r = post(&a, "/posts", ",\"credential\":\"other\"");
    ok("one for another host is not sent here", !r->ok && nothing_arrived() && !says(r, "other-secret"));
    r = post(&a, "/posts", ",\"credential\":\"nothing\"");
    ok("an unknown name", !r->ok && says(r, "no credential named") && nothing_arrived());
    r = post(&a, "/posts", ",\"credential\":\"bad\"");
    ok("a broken line is not repeated to the agent", !r->ok && !says(r, "not-a-header"));

    static const char *own[] = {
        ",\"headers\":{\"Authorization\":\"Bearer mine\"}",
        ",\"content_type\":\"text/plain\\r\\nAuthorization: Bearer mine\"",
        ",\"credential\":\"blog\\nX: y\"", ",\"credential\":{\"value\":\"mine\"}",
    };
    for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++)
        ok("the agent cannot supply its own", !post(&a, "/posts", own[i])->ok && nothing_arrived());

    snprintf(a.cfg.ai.send_hosts[0], MAX_STR, "example.com");
    r = post(&a, "http://example.com/x", ",\"credential\":\"other\"");
    ok("nor have one sent unencrypted", !r->ok && says(r, "only sent over https"));

    a = sender();
    write_credentials(0644);
    r = post(&a, "/posts", ",\"credential\":\"blog\"");
    ok("a file others can read is refused", !r->ok && says(r, "chmod 600") && nothing_arrived());
    write_credentials(0600);
    ok("nothing of it is in the environment", getenv("blog") == NULL);
}

static void test_answers(void) {
    section("what the agent is told");
    agent_t a = sender();
    const tool_result_t *r = post(&a, "/refuse", ",\"json\":{}");
    ok("a refusal, with its reason", !r->ok && says(r, "422") && says(r, "title is required"));
    r = post(&a, "/silent", ",\"json\":{}");
    ok("an unclear end is not an invitation to repeat", !r->ok && says(r, "do not simply send it again"));
    static const char *bad[] = {
        ",\"method\":\"DELETE\"", ",\"method\":\"GET\"", ",\"json\":{},\"body\":\"x\"",
        ",\"json\":\"text\"", ",\"body\":{}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        ok(bad[i], !post(&a, "/x", bad[i])->ok && nothing_arrived());
}

static void test_the_question(void) {
    section("what a person is shown before it leaves");
    char q[600], small[80];
    send_describe("{\"url\":\"https://example.com/p\",\"json\":{\"title\":\"T\"},\"credential\":\"blog\"}", q, sizeof(q));
    ok("where", strstr(q, "POST https://example.com/p") != NULL);
    ok("with which credential", strstr(q, "credential: blog") != NULL);
    ok("and what", strstr(q, "{\"title\":\"T\"}") != NULL);
    send_describe("{\"url\":\"https://example.com/p\",\"body\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}", small, sizeof(small));
    ok("a long one says that it goes on", strstr(small, "more is not shown") != NULL);

    agent_t a = sender();
    ok("asking is what happens by default", tool_default_approvals(&a, 0) && tool_needs_approval(&a, "send"));
    ok("once", tool_default_approvals(&a, 0) && a.cfg.ai.approval_count == 1);
    a = sender();
    ok("not asking has to be said", tool_default_approvals(&a, 1) && !tool_needs_approval(&a, "send"));
}

static void test_the_record(void) {
    section("the record");
    agent_t a = sender();
    fflush(stderr);
    int saved = dup(2), out = open(DIR_NAME "/log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    dup2(out, 2);
    post(&a, "/posts?a=b", ",\"json\":{\"t\":\"private words\"},\"credential\":\"blog\"");
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    close(out);
    ok("method, host and path", strstr(slurp("log"), "POST http://127.0.0.1:") && strstr(slurp("log"), "/posts?a=b"));
    ok("size and credential name", strstr(slurp("log"), "body=21 bytes credential=blog") != NULL);
    ok("not the data", strstr(slurp("log"), "private words") == NULL);
    ok("not the credential", strstr(slurp("log"), "1234567890") == NULL);
}

static int post_agent(const char *id, const char *more) {
    http_req_t req;
    http_res_t res;
    memset(&req, 0, sizeof(req));
    memset(&res, 0, sizeof(res));
    static char body[1024];
    snprintf(req.method, sizeof(req.method), "POST");
    snprintf(req.path, sizeof(req.path), "/api/agents");
    snprintf(body, sizeof(body), "{\"ws\":\"t_send_ws\",\"id\":\"%s\",\"type\":\"ai\",\"provider\":\"anthropic\","
             "\"model\":\"m\",\"tools\":[\"send\"]%s}", id, more);
    req.body = body;
    req.body_len = strlen(body);
    web_handler(&req, &res);
    if (res.body_is_heap) free(res.body);
    return res.status;
}

static void test_the_config(void) {
    section("the list and the asking survive");
    if (mkdir("workspaces", 0755) != 0 && errno != EEXIST) { ok("skipped", 1); return; }
    if (system("rm -rf workspaces/t_send_ws") != 0) {}
    workspace_t ws;
    memset(&ws, 0, sizeof(ws));
    ok("a workspace", workspace_create(&ws, "t_send_ws", "workspaces"));
    eq_int("created with a list", post_agent("asks", ",\"send_hosts\":[\"example.com\",\"localhost:8000\"]"), 201);
    eq_int("created to run alone", post_agent("alone", ",\"send_hosts\":[\"example.com\"],\"send_unattended\":true"), 201);
    eq_int("a wrong list is an error", post_agent("bad", ",\"send_hosts\":[\"https://example.com\"]"), 400);
    ok("it loads", workspace_load(&ws, "workspaces/t_send_ws"));
    agent_t *a = workspace_find_agent(&ws, "asks"), *b = workspace_find_agent(&ws, "alone");
    ok("both are there", a && b);
    if (a && b) {
        eq_int("with its hosts", a->cfg.ai.send_host_count, 2);
        eq_str("port included", a->cfg.ai.send_hosts[1], "localhost:8000");
        ok("the first one asks", tool_needs_approval(a, "send"));
        ok("the second does not", !tool_needs_approval(b, "send"));
    }
    if (system("rm -rf workspaces/t_send_ws") != 0) {}
}

int main(void) {
    setenv("PIXELGO_LOG_LEVEL", "info", 1);
    log_init();
    if (system("rm -rf " DIR_NAME) != 0 || mkdir(DIR_NAME, 0755) != 0 || !start_server()) {
        ok("the test server started", 0);
        return t_report("send");
    }
    test_it_sends();
    test_where();
    test_credentials();
    test_answers();
    test_the_question();
    test_the_record();
    test_the_config();
    kill(g_server, SIGKILL);
    waitpid(g_server, NULL, 0);
    if (system("rm -rf " DIR_NAME) != 0) ok("could not clean up", 0);
    return t_report("send");
}
