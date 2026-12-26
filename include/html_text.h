#ifndef HTML_TEXT_H
#define HTML_TEXT_H

#include <stddef.h>

/*
 * Turns the HTML of a web page into the text a person would read.
 *
 * This is a tag stripper, not an HTML parser, and it is meant to stay one. It
 * makes one pass over the page and never fails: on markup it does not
 * understand it may keep a word too many, which is still far better than the
 * markup itself.
 *
 * What is left out: scripts, styles, comments, forms' controls, drawings,
 * navigation and footers, and anything the page marks as hidden. That last one
 * is not about size - text a person cannot see is where a page would put
 * orders for a machine.
 *
 * What is kept: the text, with line breaks where the page has blocks, "# " in
 * front of headings, "- " in front of list items, " | " between table cells,
 * the alternative text of images, and the target of links. A link reads
 * "words [3]", and the targets are listed by number at the end, so a page full
 * of links does not lose its text to them.
 *
 * If the page has a <main> with something in it, only that is read.
 */

typedef struct {
    size_t text_bytes;     /* what the page's text needs, links not counted  */
    int    text_cut;       /* 1 if that did not fit                          */
    int    links;          /* different link targets in the page             */
    int    links_listed;   /* how many of them fitted                        */
    int    has_script;     /* the page loads or contains scripts             */
} html_text_info_t;

/*
 * `base` is the page's own address, used to complete relative links. Returns
 * the length of what was written, 0 when the page has no text. The input must
 * be NUL-terminated, the output always is.
 */
size_t html_to_text(const char *html, size_t len, const char *base,
                    char *out, size_t out_size, html_text_info_t *info);

/* The page's title, "" if it has none. */
void html_title(const char *html, size_t len, char *out, size_t out_size);

/* Does this look like HTML, for a page whose server did not say? */
int html_looks_like(const char *text);

/*
 * Rewrites text in Windows-1252 - which is also what pages that say ISO-8859-1
 * are in - as UTF-8. Returns the new length; stops at out_size - 1.
 */
size_t html_cp1252_to_utf8(const char *in, size_t len, char *out, size_t out_size);

/* Does the content type, or failing that a <meta> near the top of the page, name
   one of those two? */
int html_is_cp1252(const char *content_type, const char *html);

#endif
