#include "html_text.h"
#include <ctype.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define NAME_MAX_LEN 16
#define LINKS_MAX 400
#define FAILED_SKIPS_MAX 50 /* a page of nothing but unclosed elements would
                              otherwise be read to its end for each of them */
#define LINKS_SHARE 5      /* at most a fifth of the output goes to targets */

/* --- characters ----------------------------------------------------------- */

static size_t put_utf8(unsigned long c, char out[5]) {
    size_t n = 0;
    if (c < 0x80) out[n++] = (char)c;
    else if (c < 0x800) {
        out[n++] = (char)(0xC0 | (c >> 6));
        out[n++] = (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out[n++] = (char)(0xE0 | (c >> 12));
        out[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (c & 0x3F));
    } else {
        out[n++] = (char)(0xF0 | (c >> 18));
        out[n++] = (char)(0x80 | ((c >> 12) & 0x3F));
        out[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (c & 0x3F));
    }
    out[n] = 0;
    return n;
}

/* What Windows-1252 has at 0x80-0x9F, where Unicode has control characters.
   Pages also write these numbers as entities, "&#146;", and mean this. */
static unsigned long cp1252(unsigned long c) {
    static const unsigned short high[32] = {
        0x20AC, '?', 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, '?', 0x017D, '?',
        '?', 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, '?', 0x017E, 0x0178,
    };
    return c >= 0x80 && c <= 0x9F ? high[c - 0x80] : c;
}

size_t html_cp1252_to_utf8(const char *in, size_t len, char *out, size_t out_size) {
    size_t o = 0;
    if (out_size == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        char c[5];
        size_t n = put_utf8(cp1252((unsigned char)in[i]), c);
        if (o + n >= out_size) break;
        memcpy(out + o, c, n);
        o += n;
    }
    out[o] = 0;
    return o;
}

static int names_cp1252(const char *s, size_t len) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%.*s", (int)(len < sizeof(buf) - 1 ? len : sizeof(buf) - 1), s);
    return strcasestr(buf, "8859-1") && !strcasestr(buf, "8859-15") ? 1
         : strcasestr(buf, "windows-1252") || strcasestr(buf, "latin1") || strcasestr(buf, "latin-1");
}

int html_is_cp1252(const char *content_type, const char *html) {
    const char *said = content_type ? strcasestr(content_type, "charset=") : NULL;
    if (said) return names_cp1252(said, strlen(said));

    char top[2049];
    snprintf(top, sizeof(top), "%s", html);
    const char *meta = strcasestr(top, "charset=");
    return meta && names_cp1252(meta, 32);
}

/* The entity at s, which points at '&'. Returns its length and writes the text,
   or returns 0 when it is just an '&'. */
static size_t entity(const char *s, const char *end, char out[5]) {
    static const struct { const char *name; unsigned short c; } named[] = {
        { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
        { "nbsp", ' ' }, { "ndash", 0x2013 }, { "mdash", 0x2014 }, { "hellip", 0x2026 },
        { "lsquo", 0x2018 }, { "rsquo", 0x2019 }, { "sbquo", 0x201A }, { "ldquo", 0x201C },
        { "rdquo", 0x201D }, { "bdquo", 0x201E }, { "lsaquo", 0x2039 }, { "rsaquo", 0x203A },
        { "bull", 0x2022 }, { "euro", 0x20AC }, { "trade", 0x2122 }, { "larr", 0x2190 },
        { "rarr", 0x2192 }, { "uarr", 0x2191 }, { "darr", 0x2193 }, { "minus", 0x2212 },
        { "le", 0x2264 }, { "ge", 0x2265 }, { "ne", 0x2260 }, { "asymp", 0x2248 },
        { "infin", 0x221E }, { "ensp", ' ' }, { "emsp", ' ' }, { "thinsp", ' ' },
        { "shy", 0 }, { "zwnj", 0 }, { "zwj", 0 }, { "OElig", 0x0152 }, { "oelig", 0x0153 },
        { "Scaron", 0x0160 }, { "scaron", 0x0161 }, { "check", 0x2713 },
    };
    /* 0xA1-0xFF, in order */
    static const char *latin[] = {
        "iexcl","cent","pound","curren","yen","brvbar","sect","uml","copy","ordf","laquo","not",
        "","reg","macr","deg","plusmn","sup2","sup3","acute","micro","para","middot","cedil",
        "sup1","ordm","raquo","frac14","frac12","frac34","iquest","Agrave","Aacute","Acirc",
        "Atilde","Auml","Aring","AElig","Ccedil","Egrave","Eacute","Ecirc","Euml","Igrave",
        "Iacute","Icirc","Iuml","ETH","Ntilde","Ograve","Oacute","Ocirc","Otilde","Ouml",
        "times","Oslash","Ugrave","Uacute","Ucirc","Uuml","Yacute","THORN","szlig","agrave",
        "aacute","acirc","atilde","auml","aring","aelig","ccedil","egrave","eacute","ecirc",
        "euml","igrave","iacute","icirc","iuml","eth","ntilde","ograve","oacute","ocirc",
        "otilde","ouml","divide","oslash","ugrave","uacute","ucirc","uuml","yacute","thorn","yuml",
    };
    out[0] = 0;
    const char *p = s + 1;

    if (p < end && *p == '#') {
        p++;
        int hex = p < end && (*p == 'x' || *p == 'X');
        if (hex) p++;
        const char *digits = p;
        unsigned long c = 0;
        for (; p < end && (hex ? isxdigit((unsigned char)*p) : isdigit((unsigned char)*p)); p++) {
            int d = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
            if (c <= 0x10FFFF) c = c * (hex ? 16 : 10) + (unsigned long)d;
        }
        if (p == digits) return 0;
        if (p < end && *p == ';') p++;
        c = cp1252(c);
        if (c == 0xA0) c = ' ';
        if (c == 0 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
        put_utf8(c, out);
        return (size_t)(p - s);
    }

    char name[NAME_MAX_LEN];
    size_t n = 0;
    while (p < end && isalnum((unsigned char)*p) && n < sizeof(name) - 1) name[n++] = *p++;
    name[n] = 0;
    /* Without the ';' it is more often an address, "?a=1&copy=2". */
    if (n == 0 || p >= end || *p != ';') return 0;
    size_t used = (size_t)(p - s) + 1;

    for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++)
        if (strcmp(name, named[i].name) == 0) {
            if (named[i].c) put_utf8(named[i].c, out);
            return used;
        }
    for (size_t i = 0; i < sizeof(latin) / sizeof(latin[0]); i++)
        if (strcmp(name, latin[i]) == 0) { put_utf8(0xA1 + i, out); return used; }
    return 0;
}

/* --- tags ----------------------------------------------------------------- */

typedef struct {
    char name[NAME_MAX_LEN];   /* lower case; "" if the name is longer       */
    int  closing;
    int  self_closed;
    const char *attrs;         /* from here up to `end`, '>' not included    */
    const char *end;
    const char *next;          /* the first character after the tag          */
} tag_t;

/* Reads the tag at s, which points at '<'. Returns 0 if it is not one: "a < b". */
static int read_tag(const char *s, const char *end, tag_t *t) {
    const char *p = s + 1;
    memset(t, 0, sizeof(*t));
    if (p < end && *p == '/') { t->closing = 1; p++; }
    if (p >= end || !isalpha((unsigned char)*p)) return 0;

    size_t n = 0;
    while (p < end && !isspace((unsigned char)*p) && *p != '>' && *p != '/') {
        if (n < sizeof(t->name)) t->name[n] = (char)tolower((unsigned char)*p);
        n++; p++;
    }
    if (n >= sizeof(t->name)) t->name[0] = 0;
    else t->name[n] = 0;

    t->attrs = p;
    char quote = 0;
    for (; p < end; p++) {
        if (quote) { if (*p == quote) quote = 0; }
        else if ((*p == '"' || *p == '\'') && p[-1] == '=') quote = *p;
        else if (*p == '>') break;
    }
    if (p >= end) return 0;   /* never closed: the page was cut inside it */
    t->end = p;
    t->self_closed = p[-1] == '/';
    t->next = p + 1;
    return 1;
}

/* read_tag said no: is it because no '>' is left in the page? Then nothing after
   this point is a tag either, and looking again from every '<' would take for
   ever. */
static int never_closed(const char *s, const char *end) {
    const char *p = s + 1;
    if (p < end && *p == '/') p++;
    return p < end && isalpha((unsigned char)*p);
}

/* The value of an attribute, entities decoded. Returns 1 if it is there, also
   when it has no value. */
static int attr(const tag_t *t, const char *name, char *out, size_t out_size) {
    const char *p = t->attrs;
    size_t want = strlen(name);
    if (out_size) out[0] = 0;

    while (p < t->end) {
        while (p < t->end && (isspace((unsigned char)*p) || *p == '/')) p++;
        const char *key = p;
        while (p < t->end && *p != '=' && !isspace((unsigned char)*p) && *p != '/') p++;
        size_t klen = (size_t)(p - key);
        if (klen == 0) { p++; continue; }
        while (p < t->end && isspace((unsigned char)*p)) p++;

        const char *v = p, *vend = p;
        if (p < t->end && *p == '=') {
            p++;
            while (p < t->end && isspace((unsigned char)*p)) p++;
            char q = p < t->end && (*p == '"' || *p == '\'') ? *p : 0;
            if (q) p++;
            v = p;
            while (p < t->end && (q ? *p != q : !isspace((unsigned char)*p))) p++;
            vend = p;
            if (q && p < t->end) p++;
        }
        if (klen != want || strncasecmp(key, name, klen) != 0) continue;

        size_t o = 0;
        while (v < vend) {
            char c[5] = { *v, 0 };
            size_t used = *v == '&' ? entity(v, vend, c) : 0;
            if (used == 0) { c[0] = *v; c[1] = 0; used = 1; }
            size_t n = strlen(c);
            if (o + n >= out_size) break;
            memcpy(out + o, c, n);
            o += n;
            v += used;
        }
        if (out_size) out[o] = 0;
        return 1;
    }
    return 0;
}

static int one_of(const char *name, const char *list) {
    size_t n = strlen(name);
    if (n == 0) return 0;
    for (const char *p = list; (p = strstr(p, name)) != NULL; p += n)
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0)) return 1;
    return 0;
}

static int is_void(const char *n) {
    return one_of(n, "area base br col embed hr img input link meta source track wbr");
}

/* Elements whose content is not something to read. */
static int is_left_out(const char *n) {
    return one_of(n, "script style noscript template svg math iframe object canvas "
                     "audio video select button nav footer dialog");
}

/* Hidden by the page itself. A stylesheet can hide things too, and that we
   cannot see. */
static int is_hidden(const tag_t *t) {
    char v[512];
    if (attr(t, "hidden", v, sizeof(v)) && strcasecmp(v, "until-found") != 0) return 1;
    if (attr(t, "aria-hidden", v, sizeof(v)) && strcasecmp(v, "true") == 0) return 1;
    if (attr(t, "role", v, sizeof(v)) && strcasecmp(v, "navigation") == 0) return 1;
    if (attr(t, "style", v, sizeof(v))) {
        char s[512];
        size_t n = 0;
        for (const char *p = v; *p; p++)
            if (!isspace((unsigned char)*p)) s[n++] = (char)tolower((unsigned char)*p);
        s[n] = 0;
        const char *size = strstr(s, "font-size:0");
        if (strstr(s, "display:none") || strstr(s, "visibility:hidden") ||
            (size && size[11] != '.')) return 1;
    }
    return 0;
}

/* Everything up to the end of the element that `t` opens, or NULL when that
   cannot be told - then its content is kept rather than the rest of the page
   thrown away. */
static const char *skip_element(const tag_t *t, const char *end) {
    const char *p = t->next;

    if (one_of(t->name, "script style")) {   /* its content is not markup */
        char close[NAME_MAX_LEN + 3];
        size_t n = (size_t)snprintf(close, sizeof(close), "</%s", t->name);
        for (; p + n <= end; p++)
            if (*p == '<' && strncasecmp(p, close, n) == 0) {
                const char *gt = memchr(p, '>', (size_t)(end - p));
                return gt ? gt + 1 : end;
            }
        return end;   /* cut in the middle of a script: there is no text in it */
    }

    /* These may be left open, so another one of the same ends it as well. */
    int loose = one_of(t->name, "p li dt dd tr td th option");
    int depth = 1;
    while (p < end && (p = memchr(p, '<', (size_t)(end - p))) != NULL) {
        if (end - p >= 4 && strncmp(p, "<!--", 4) == 0) {
            const char *c = strstr(p + 4, "-->");
            if (!c) return NULL;
            p = c + 3;
            continue;
        }
        tag_t in;
        if (!read_tag(p, end, &in)) {
            if (never_closed(p, end)) return NULL;
            p++;
            continue;
        }
        if (!in.closing && one_of(in.name, "script style")) { p = skip_element(&in, end); continue; }
        if (strcmp(in.name, t->name) == 0) {
            if (loose && !in.closing) return p;
            if (in.closing && --depth == 0) return in.next;
            if (!in.closing && !in.self_closed) depth++;
        }
        p = in.next;
    }
    return NULL;
}

/* --- output --------------------------------------------------------------- */

typedef struct {
    char  *data;
    size_t size, cap;
    size_t needed;      /* what everything would have taken                  */
    int    newlines;    /* line breaks waiting to be written, at most 2      */
    int    space;       /* a space waiting to be written                     */
    int    cut;
} out_t;

static void put(out_t *o, const char *s, size_t n) {
    o->needed += n;
    if (o->cut || o->size + n >= o->cap) { o->cut = 1; return; }
    memcpy(o->data + o->size, s, n);
    o->size += n;
    o->data[o->size] = 0;
}

/* Breaks and spaces are written only when something follows them, so there are
   none at the ends and never a run of them. */
static void word(out_t *o, const char *s, size_t n) {
    if (n == 0) return;
    if (o->needed > 0) {
        if (o->newlines) put(o, "\n\n", (size_t)o->newlines);
        else if (o->space) put(o, " ", 1);
    }
    o->newlines = o->space = 0;
    put(o, s, n);
}

static void lines(out_t *o, int n) { if (n > o->newlines) o->newlines = n; }

/* --- links ---------------------------------------------------------------- */

typedef struct {
    char *target[LINKS_MAX];
    int   count;
} links_t;

static void links_free(links_t *l) {
    for (int i = 0; i < l->count; i++) free(l->target[i]);
    l->count = 0;
}

/* The number of this target, or 0 if it is not one worth keeping. */
static int link_number(links_t *l, const char *base, const char *href) {
    while (isspace((unsigned char)*href)) href++;
    if (!href[0] || href[0] == '#') return 0;

    CURLU *u = curl_url();
    char *full = NULL, *scheme = NULL;
    int number = 0;
    if (u && (!base || !base[0] || curl_url_set(u, CURLUPART_URL, base, 0) == CURLUE_OK) &&
        curl_url_set(u, CURLUPART_URL, href, CURLU_URLENCODE | CURLU_NON_SUPPORT_SCHEME) == CURLUE_OK &&
        curl_url_set(u, CURLUPART_FRAGMENT, NULL, 0) == CURLUE_OK &&
        curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
        (strcmp(scheme, "http") == 0 || strcmp(scheme, "https") == 0) &&
        curl_url_get(u, CURLUPART_URL, &full, 0) == CURLUE_OK && strlen(full) < 1024) {
        for (int i = 0; i < l->count && !number; i++)
            if (strcmp(l->target[i], full) == 0) number = i + 1;
        if (!number && l->count < LINKS_MAX && (l->target[l->count] = strdup(full)) != NULL)
            number = ++l->count;
    }
    curl_free(full);
    curl_free(scheme);
    curl_url_cleanup(u);
    return number;
}

/* --- the page ------------------------------------------------------------- */

static void convert(const char *p, const char *end, const char *base,
                    out_t *o, links_t *links, html_text_info_t *info) {
    int pre = 0, link = 0, failed_skips = 0;
    size_t link_from = 0;

    while (p < end) {
        if (*p == '<') {
            if (end - p >= 4 && strncmp(p, "<!--", 4) == 0) {
                const char *c = strstr(p + 4, "-->");
                p = c && c < end ? c + 3 : end;
                continue;
            }
            if (p + 1 < end && (p[1] == '!' || p[1] == '?')) {
                const char *c = memchr(p, '>', (size_t)(end - p));
                p = c ? c + 1 : end;
                continue;
            }
            tag_t t;
            if (!read_tag(p, end, &t)) {
                /* Either a '<' in the text, or a tag the page was cut inside. */
                if (never_closed(p, end)) break;
                word(o, "<", 1);
                p++;
                continue;
            }
            p = t.next;
            const char *n = t.name;
            if (strcmp(n, "script") == 0) info->has_script = 1;

            if (!t.closing && !t.self_closed && !is_void(n) &&
                failed_skips < FAILED_SKIPS_MAX && (is_left_out(n) || is_hidden(&t))) {
                const char *after = skip_element(&t, end);
                if (after) { p = after; o->space = 1; continue; }
                failed_skips++;
            }

            if (strcmp(n, "a") == 0) {
                /* The number goes after the words, and only if there were any. */
                if (link && o->needed > link_from) {
                    char mark[16];
                    int m = snprintf(mark, sizeof(mark), " [%d]", link);
                    int s = o->space, nl = o->newlines;
                    o->space = o->newlines = 0;
                    put(o, mark, (size_t)m);
                    o->space = s; o->newlines = nl;
                }
                link = 0;
                char href[1024];
                if (!t.closing && attr(&t, "href", href, sizeof(href))) {
                    link = link_number(links, base, href);
                    link_from = o->needed;
                }
            } else if (strcmp(n, "br") == 0) {
                lines(o, 1);
            } else if (strcmp(n, "pre") == 0) {
                pre = !t.closing;
                lines(o, 2);
            } else if (strcmp(n, "li") == 0) {
                lines(o, 1);
                if (!t.closing) { word(o, "-", 1); o->space = 1; }
            } else if (n[0] == 'h' && n[1] >= '1' && n[1] <= '6' && !n[2]) {
                lines(o, 2);
                if (!t.closing) { word(o, "######", (size_t)(n[1] - '0')); o->space = 1; }
            } else if (one_of(n, "td th")) {
                if (t.closing) { word(o, " |", 2); o->space = 1; }
            } else if (one_of(n, "tr dt dd option label figcaption caption")) {
                lines(o, 1);
            } else if (one_of(n, "p table ul ol dl blockquote section article hr h div header "
                                 "main aside figure form fieldset address details summary title body")) {
                lines(o, one_of(n, "div header form details summary fieldset address") ? 1 : 2);
            } else if (strcmp(n, "img") == 0) {
                char alt[300];
                if (attr(&t, "alt", alt, sizeof(alt)) && alt[0]) {
                    word(o, "[image: ", 8);
                    put(o, alt, strlen(alt));
                    put(o, "]", 1);
                }
            }
            continue;
        }

        if (isspace((unsigned char)*p)) {
            if (pre && *p == '\n') {
                if (o->newlines < 2) o->newlines++;
                o->space = 0;
            } else if (pre && o->newlines) {
                /* the indentation of a line of code means something */
                const char *from = p;
                while (p < end && (*p == ' ' || *p == '\t')) p++;
                if (p < end && *p != '\n' && *p != '\r' && p > from) { word(o, from, (size_t)(p - from)); continue; }
                if (p > from) continue;
            } else o->space = 1;
            p++;
            continue;
        }

        /* A run of ordinary characters, or one entity. */
        char c[5];
        size_t used = *p == '&' ? entity(p, end, c) : 0;
        if (used) {
            if (c[0] == ' ' && !c[1]) o->space = 1;
            else word(o, c, strlen(c));
            p += used;
            continue;
        }
        const char *from = p++;
        while (p < end && *p != '<' && *p != '&' && !isspace((unsigned char)*p)) p++;
        word(o, from, (size_t)(p - from));
    }
}

/* Finds what is inside the first <tag> of the page, comments and scripts not
   counted. */
static int find_inside(const char *html, const char *end, const char *tag,
                       const char **from, const char **to) {
    for (const char *p = html; p < end && (p = memchr(p, '<', (size_t)(end - p))) != NULL; ) {
        if (end - p >= 4 && strncmp(p, "<!--", 4) == 0) {
            const char *c = strstr(p + 4, "-->");
            if (!c) return 0;
            p = c + 3;
            continue;
        }
        tag_t t;
        if (!read_tag(p, end, &t)) {
            if (never_closed(p, end)) return 0;
            p++;
            continue;
        }
        if (!t.closing && one_of(t.name, "script style")) { p = skip_element(&t, end); continue; }
        if (!t.closing && strcmp(t.name, tag) == 0) {
            const char *after = skip_element(&t, end);
            *from = t.next;
            *to = after ? after : end;
            return 1;
        }
        p = t.next;
    }
    return 0;
}

void html_title(const char *html, size_t len, char *out, size_t out_size) {
    const char *from, *to;
    if (out_size == 0) return;
    out[0] = 0;
    if (!find_inside(html, html + len, "title", &from, &to)) return;
    links_t links = { .count = 0 };
    html_text_info_t info = { 0 };
    out_t o = { .data = out, .cap = out_size };
    convert(from, to, "", &o, &links, &info);
    links_free(&links);   /* a title has none, unless the page is broken */
}

int html_looks_like(const char *text) {
    while (isspace((unsigned char)*text)) text++;
    return strncasecmp(text, "<!doctype html", 14) == 0 || strncasecmp(text, "<html", 5) == 0;
}

size_t html_to_text(const char *html, size_t len, const char *base,
                    char *out, size_t out_size, html_text_info_t *info) {
    html_text_info_t unused;
    if (!info) info = &unused;
    memset(info, 0, sizeof(*info));
    if (out_size == 0) return 0;
    out[0] = 0;

    const char *end = html + len, *from, *to;
    size_t cap = out_size - out_size / LINKS_SHARE;
    links_t links = { .count = 0 };
    out_t o = { .data = out, .cap = cap };

    /* The part that is the page, if it says so and there is something in it. */
    int found = find_inside(html, end, "main", &from, &to);
    if (found) convert(from, to, base, &o, &links, info);
    if (!found || o.needed < 200) {
        links_free(&links);
        o = (out_t){ .data = out, .cap = cap };
        out[0] = 0;
        if (!find_inside(html, end, "body", &from, &to)) { from = html; to = end; }
        convert(from, to, base, &o, &links, info);
    }
    info->text_bytes = o.needed;
    info->text_cut = o.cut;
    info->links = links.count;
    if (strcasestr(html, "<script")) info->has_script = 1;

    /* Only targets whose number can be seen: with the text cut, the rest would
       be numbers that lead nowhere. */
    if (links.count > 0 && o.size > 0) {
        o.cap = out_size;
        o.cut = 0;
        static const char title[] = "\n\nLinks:";
        put(&o, title, sizeof(title) - 1);
        for (int i = 0; i < links.count; i++) {
            char mark[16], line[1100];
            snprintf(mark, sizeof(mark), "[%d]", i + 1);
            if (info->text_cut && !strstr(out, mark)) continue;
            int n = snprintf(line, sizeof(line), "\n%s %s", mark, links.target[i]);
            put(&o, line, (size_t)n);
            if (o.cut) break;
            info->links_listed++;
        }
    }
    links_free(&links);
    return o.size;
}
