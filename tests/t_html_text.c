#include "test.h"
#include "html_text.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * What an agent reads of a page.
 *
 * Most of a page is markup, and a tool result has room for 30 KB. If the wrong
 * part is kept, the agent works from a menu. The other half of the tests is
 * about pages written to cause trouble: text a person cannot see, and markup
 * that never ends.
 */

static char out[30000];
static html_text_info_t info;

static const char *text_of(const char *html) {
    html_to_text(html, strlen(html), "https://example.com/docs/page?x=1", out, sizeof(out), &info);
    return out;
}

static void reads(const char *what, const char *html, const char *want) {
    eq_str(what, text_of(html), want);
}

static void test_shape(void) {
    section("the shape of a page");
    reads("paragraphs", "<p>one</p>\n\n  <p>two\n three</p>", "one\n\ntwo three");
    reads("headings and lists", "<h2>Title</h2><ul><li>a<li>b</ul>", "## Title\n\n- a\n- b");
    reads("a table", "<table><tr><td>a</td><td>b</td></tr><tr><td>c</td></tr></table>", "a | b |\nc |");
    reads("a line break", "a<br>b", "a\nb");
    reads("code keeps its lines", "<pre>if (x)\n    y();\n</pre>after", "if (x)\n    y();\n\nafter");
    reads("inline tags do not split words", "un<b>believ</b>able, <i>really</i>!", "unbelievable, really!");
    reads("an image has words", "<img src=x alt='A &amp; B'>", "[image: A & B]");
    reads("'<' that is not a tag", "a < b and 3<4", "a < b and 3<4");
}

static void test_left_out(void) {
    section("what is not something to read");
    reads("scripts and styles", "<script>if(a<b){'</p>'}</script>x<style>p{}</style>y", "x y");
    reads("comments", "a<!-- <p>no</p> -->b", "ab");
    reads("menus and footers", "<nav><ul><li>Home</ul></nav><p>text</p><footer>(c)</footer>", "text");
    reads("one menu inside another", "<nav>a<nav>b</nav>c</nav>text", "text");
    reads("drawings", "<svg><title>icon</title><path d='M0'/></svg>text", "text");
    reads("a menu that never ends does not take the page with it", "<nav>menu<p>text</p>", "menu\n\ntext");
}

static void test_hidden(void) {
    section("what a person could not see");
    static const char *ways[] = {
        "<div hidden>X</div>ok", "<div style='display: none'>X</div>ok",
        "<span STYLE=\"color:red;Visibility:Hidden\">X</span>ok",
        "<p aria-hidden=true>X</p>ok", "<div style='font-size:0'>X</div>ok",
        "<div hidden><div>X</div>X</div>ok", "<ul><li hidden>X<li>ok</ul>",
        "<!-- X -->ok", "<template>X</template>ok", "<noscript>X</noscript>ok",
        "<div style='display&#58;none'>X</div>ok",
    };
    for (size_t i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
        const char *t = text_of(ways[i]);
        ok(ways[i], strstr(t, "ok") && !strchr(t, 'X'));
    }
}

static void test_links(void) {
    section("links");
    reads("the target is completed and listed",
          "<a href='../a?b=1&amp;c=2#top'>one</a> <a href=/z>two</a>",
          "one [1] two [2]\n\nLinks:\n[1] https://example.com/a?b=1&c=2\n[2] https://example.com/z");
    reads("the same target has one number", "<a href=/z>a</a> <a href=/z#x>b</a>",
          "a [1] b [1]\n\nLinks:\n[1] https://example.com/z");
    reads("a place in this page is not one", "<a href=#part>part</a>", "part");
    reads("nor is a script or an address", "<a href='javascript:x()'>a</a> <a href=mailto:a@b.c>b</a>", "a b");
}

static void test_characters(void) {
    section("characters");
    reads("names", "&lt;b&gt; &amp;amp; caf&eacute; &euro;5 &szlig;&Uuml;&yuml;", "<b> &amp; caf\xC3\xA9 \xE2\x82\xAC""5 \xC3\x9F\xC3\x9C\xC3\xBF");
    reads("numbers", "&#65;&#x42; &#8217; &#146;", "AB \xE2\x80\x99 \xE2\x80\x99");
    reads("an impossible one", "a&#0;b&#x110000;c&#xD800;", "a\xEF\xBF\xBD""b\xEF\xBF\xBD""c\xEF\xBF\xBD");
    reads("an '&' that is only that", "AT&T a?b=1&copy=2", "AT&T a?b=1&copy=2");

    char wide[64];
    html_cp1252_to_utf8("caf\xE9 \x93x\x94", 8, wide, sizeof(wide));
    eq_str("an old page's own characters", wide, "caf\xC3\xA9 \xE2\x80\x9Cx\xE2\x80\x9D");
    ok("named by the server", html_is_cp1252("text/html; charset=ISO-8859-1", ""));
    ok("or by the page", html_is_cp1252("text/html", "<meta charset=windows-1252>"));
    ok("the server's word counts first", !html_is_cp1252("text/html; charset=utf-8", "<meta charset=latin1>"));
}

static void test_no_text(void) {
    section("a page without text");
    eq_int("nothing", (long)strlen(text_of("<html><body></body></html>")), 0);
    ok("and no script to blame", !info.has_script);
    eq_int("a page JavaScript would build", (long)strlen(text_of(
        "<head><title>App</title></head><body><noscript>Enable JavaScript</noscript>"
        "<div id=root></div><script src=/app.js></script></body>")), 0);
    ok("is told apart", info.has_script);
}

static void test_the_cut(void) {
    section("a page that does not fit");
    size_t n = 0;
    static char big[200000];
    for (int i = 0; i < 4000; i++)
        n += (size_t)snprintf(big + n, sizeof(big) - n, "<p>line %d <a href=/%d>go</a></p>", i, i);
    char small[2000];
    size_t got = html_to_text(big, n, "https://example.com/", small, sizeof(small), &info);
    ok("it is cut", info.text_cut);
    ok("inside the space there is", got == strlen(small) && got < sizeof(small));
    ok("what it would have needed is known", info.text_bytes > 40000);
    ok("it starts at the start", strncmp(small, "line 0 go [1]", 13) == 0);
    ok("targets still have room", info.links_listed > 0 && strstr(small, "\n[1] https://example.com/0"));
    ok("and it is known that some are missing", info.links_listed < info.links);
}

static char *load(const char *path, size_t *len) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *b = malloc(400000);
    *len = b ? fread(b, 1, 399999, f) : 0;
    if (b) b[*len] = 0;
    fclose(f);
    return b;
}

static void page(const char *path, const char *starts, const char *contains, const char *lacks) {
    size_t len = 0;
    char *html = load(path, &len);
    ok(path, html != NULL);
    if (!html) return;
    size_t got = html_to_text(html, len, "https://example.com/", out, sizeof(out), &info);
    ok("  it starts with what the page is about", strncmp(out, starts, strlen(starts)) == 0);
    ok("  what matters is there", strstr(out, contains) != NULL);
    ok("  the page's machinery is not", strstr(out, lacks) == NULL);
    ok("  no tag is left", strstr(out, "</") == NULL);
    ok("  it is shorter", got < len);
    free(html);
}

static void test_real_pages(void) {
    section("real pages");
    page("tests/pages/pypi-six.page", "# six ", "Python 2 and 3 compatibility library", "Skip to main content");
    page("tests/pages/sqlite-wasm-index.page", "sqlite3 WASM test pages", "must be served via an HTTP server", "font-family");

    size_t len = 0;
    char *shell = load("tests/pages/react-app-shell.page", &len);
    ok("tests/pages/react-app-shell.page", shell != NULL);
    if (shell) eq_int("  has no text", (long)html_to_text(shell, len, "", out, sizeof(out), &info), 0);
    free(shell);
}

/* A page can be anything. Whatever it is, the work must end soon and stay inside
   its buffers. */
static void test_hostile_markup(void) {
    section("markup written to cause trouble");
    static const char *bits[] = {
        "<nav>", "<div hidden>", "<!--", "<a href=/x>", "<script>", "<a b=\"", "<", "&", "&#",
        "<li hidden>", "<title>", "</nav", "<main>", "<pre> ", "<svg><!--", "<p style='", "<td>x",
    };
    static char bad[1000001];
    clock_t start = clock();
    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
        size_t n = 0, l = strlen(bits[i]);
        while (n + l < 1000000) { memcpy(bad + n, bits[i], l); n += l; }
        bad[n] = 0;
        size_t got = html_to_text(bad, n, "https://example.com/", out, sizeof(out), &info);
        ok(bits[i], got < sizeof(out) && out[got] == 0);
    }
    double seconds = (double)(clock() - start) / CLOCKS_PER_SEC;
    printf("    --    %.1f s for %zu pages of 1 MB\n", seconds, sizeof(bits) / sizeof(bits[0]));
    ok("none of them takes long", seconds < 30);

    char tiny[4];
    for (size_t size = 0; size <= sizeof(tiny); size++) {
        tiny[0] = 0;
        html_to_text("<p>abc &euro; <a href=/x>d</a>", 30, "", tiny, size, NULL);
        ok("a tiny buffer", size == 0 || strlen(tiny) < size);
    }
}

int main(void) {
    test_shape();
    test_left_out();
    test_hidden();
    test_links();
    test_characters();
    test_no_text();
    test_the_cut();
    test_real_pages();
    test_hostile_markup();
    return t_report("html_text");
}
