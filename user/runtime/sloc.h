#ifndef OUROS_SLOC_H
#define OUROS_SLOC_H
/* uloc (task 688): code, comment and blank lines per language, as cloc
 * counts them. A line of only blanks is blank, even inside a comment or
 * string; a line with any code is code; any other line is a comment.
 *   C (.c .h) and assembly (.s .S .asm): block and line comments, strings;
 *     in assembly also '#' plus a blank at the start of a line.
 *   Python (.py): '#' comments; a triple-quoted string that starts a
 *     statement is a docstring and counts as comment.
 *   PowerShell (.ps1 .psm1 .psd1): '#' and <# #> comments, strings that
 *     span lines and here-strings.
 *   Shell (.sh .bash): '#' at the start of a word, quotes and here-documents.
 *   Markdown (.md .markdown): <!-- --> comments; other text is code.
 * Input arrives in pieces of any size. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum sl_language { SL_C, SL_ASSEMBLY, SL_PYTHON, SL_POWERSHELL, SL_SHELL, SL_MARKDOWN, SL_LANGUAGES };
enum { SL_LINE_BYTES = 1024, SL_DELIMITER_BYTES = 64 };

struct sl_counts {
    uint64_t files, blank, comment, code;
};

/* One file's counting state: the current line (or the unread end of a
 * long one) and what is open across lines. */
struct sl_file {
    enum sl_language language;
    unsigned state, depth, delimiter_bytes, pending_bytes;
    char quote, close, before, herestring_next;
    bool triple, docstring, continued, escape_end, partial, code, comment, heredoc_next, strip_tabs;
    char delimiter[SL_DELIMITER_BYTES], pending[SL_DELIMITER_BYTES];
    size_t used;
    char line[SL_LINE_BYTES];
    struct sl_counts counts;
};

/* The language of a file name by its extension, in any case, or
 * SL_LANGUAGES for none. */
enum sl_language sl_language(const char *name);
const char *sl_name(enum sl_language);
void sl_begin(struct sl_file *, enum sl_language);
void sl_feed(struct sl_file *, const char *data, size_t bytes);
/* Counts a final line without a newline and adds the file to total. */
void sl_end(struct sl_file *, struct sl_counts *total);
#endif
