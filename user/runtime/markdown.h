#ifndef OUROS_MARKDOWN_H
#define OUROS_MARKDOWN_H
/* umd (task 672): a CommonMark subset to HTML or terminal text.
 *
 * Blocks: ATX and setext headings, paragraphs, thematic breaks, fenced and
 * indented code, block quotes, bullet and ordered lists (tight or loose,
 * nested by indentation). Inlines: code spans, emphasis and strong
 * emphasis with * and _, links [text](url "title"), autolinks <url>,
 * backslash escapes, hard line breaks, and HTML escaping. Raw HTML,
 * reference links, tables and entities are not supported. */
#include <stdbool.h>
#include <stddef.h>

typedef bool (*md_write)(void *context, const char *data, size_t bytes);
enum md_format { MD_HTML, MD_TEXT };

/* Renders a whole document. Returns false on an output failure or input
 * larger than 64 KiB. */
bool md_render(const char *text, size_t bytes, enum md_format, md_write, void *context);
#endif
