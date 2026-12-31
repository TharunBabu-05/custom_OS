#include "http_net.h"
#include "text_io.h"
#include "libc.h"

enum { LINKS = 32 };
static struct page {
    char tag[512], entity[16], target[LINKS][HTTP1_PATH_MAX];
    char output[256];
    size_t used, tag_bytes, entity_bytes;
    unsigned links, hidden;
    char quote;
    bool in_tag, comment, pre, heading, space, line, ansi;
} page;

static bool flush(struct page *p)
{
    bool ok = text_write(p->output, p->used);
    p->used = 0;
    return ok;
}
static bool put(struct page *p, char c)
{
    if (p->used == sizeof(p->output) && !flush(p)) { return false; }
    p->output[p->used++] = c;
    p->line = c == '\n';
    return true;
}
static bool literal(struct page *p, const char *text)
{
    for (; *text; ++text) {
        if (!put(p, *text)) { return false; }
    }
    return true;
}
static bool character(struct page *p, unsigned char c)
{
    if (p->hidden) { return true; }
    if (c < 32 && c != '\n' && c != '\t' && c != '\r') { return true; }
    if (c >= 127) { c = '?'; }
    if (!p->pre && isspace(c)) {
        p->space = !p->line;
        return true;
    }
    if (c == '\r') { return true; }
    if (p->space && !put(p, ' ')) { return false; }
    p->space = false;
    return put(p, (char)c);
}
static bool newline(struct page *p)
{
    p->space = false;
    return p->line || put(p, '\n');
}
static bool equal(const char *start, size_t length, const char *word)
{
    if (strlen(word) != length) { return false; }
    for (size_t i = 0; i < length; ++i) {
        if (tolower((unsigned char)start[i]) != word[i]) { return false; }
    }
    return true;
}
static bool href(const char *attrs, const char **text, size_t *bytes)
{
    while (*attrs) {
        while (isspace((unsigned char)*attrs)) { ++attrs; }
        const char *name = attrs;
        while (isalnum((unsigned char)*attrs) || *attrs == '-' || *attrs == '_') { ++attrs; }
        if (name == attrs) { return false; }
        bool link = equal(name, (size_t)(attrs - name), "href");
        while (isspace((unsigned char)*attrs)) { ++attrs; }
        if (*attrs != '=') { continue; }
        ++attrs;
        while (isspace((unsigned char)*attrs)) { ++attrs; }
        char quote = *attrs == '"' || *attrs == '\'' ? *attrs++ : 0;
        const char *value = attrs;
        while (*attrs && (quote ? *attrs != quote : !isspace((unsigned char)*attrs))) { ++attrs; }
        if (link && (!quote || *attrs)) {
            *text = value;
            *bytes = (size_t)(attrs - value);
            return true;
        }
        if (quote && *attrs) { ++attrs; }
    }
    return false;
}
static bool resolve(char out[HTTP1_PATH_MAX], const char *base, const char *link, size_t bytes)
{
    if (!bytes || (link[0] == '/' && bytes >= 2 && link[1] == '/')) { return false; }
    const char *fragment = memchr(link, '#', bytes);
    if (fragment) { bytes = (size_t)(fragment - link); }
    if (!bytes) { return false; }
    for (size_t i = 0; i < bytes; ++i) {
        unsigned char c = (unsigned char)link[i];
        if (c <= 32 || c >= 127 || c == ':' || c == '\\') { return false; }
    }
    size_t prefix = 0;
    if (*link != '/') {
        const char *query = strchr(base, '?');
        if (!query) { query = base + strlen(base); }
        if (*link == '?') {
            prefix = (size_t)(query - base);
        } else {
            while (query > base && query[-1] != '/') { --query; }
            prefix = (size_t)(query - base);
        }
    }
    if (prefix + bytes >= HTTP1_PATH_MAX) { return false; }
    memcpy(out, base, prefix);
    memcpy(out + prefix, link, bytes);
    out[prefix + bytes] = 0;
    return out[0] == '/';
}
static bool tag(struct page *p, const char *base)
{
    p->tag[p->tag_bytes] = 0;
    const char *name = p->tag;
    bool close = *name == '/';
    if (close) { ++name; }
    const char *end = name;
    while (isalnum((unsigned char)*end)) { ++end; }
    size_t length = (size_t)(end - name);
    unsigned hidden = equal(name, length, "script") ? 1
        : equal(name, length, "style")              ? 2
        : equal(name, length, "head")               ? 3
                                                    : 0;
    if (p->hidden) {
        if (close && hidden == p->hidden) { p->hidden = 0; }
        return true;
    }
    if (hidden && !close) {
        p->hidden = hidden;
        return true;
    }
    if (length == 2 && tolower((unsigned char)name[0]) == 'h' && name[1] >= '1' && name[1] <= '6') {
        p->heading = !close && p->ansi;
        return close ? (!p->ansi || literal(p, "\033[0m")) && newline(p)
                     : newline(p) && (!p->ansi || literal(p, "\033[1m"));
    }
    if (equal(name, length, "pre")) {
        p->pre = !close;
        return newline(p);
    }
    if (equal(name, length, "p") || equal(name, length, "div") || equal(name, length, "br") ||
        equal(name, length, "li") || equal(name, length, "blockquote")) {
        return newline(p);
    }
    if (!close && equal(name, length, "a") && p->links < LINKS) {
        const char *link = NULL;
        size_t bytes = 0;
        if (href(end, &link, &bytes) && resolve(p->target[p->links], base, link, bytes)) {
            char label[12];
            snprintf(label, sizeof(label), "[%u] ", ++p->links);
            if (p->space && !put(p, ' ')) { return false; }
            p->space = false;
            return literal(p, label);
        }
    }
    return true;
}
static bool body(void *context, const void *data, size_t bytes)
{
    const char *base = context;
    struct page *p = &page;
    const unsigned char *text = data;
    for (size_t i = 0; i < bytes; ++i) {
        unsigned char c = text[i];
        if (p->in_tag) {
            if (p->comment) {
                if (c == '-' && p->tag_bytes < 2) {
                    ++p->tag_bytes;
                } else if (c == '>' && p->tag_bytes == 2) {
                    p->comment = p->in_tag = false;
                } else if (c != '-') {
                    p->tag_bytes = 0;
                }
                continue;
            }
            if (p->quote) {
                if (c == (unsigned char)p->quote) { p->quote = 0; }
            } else if (c == '"' || c == '\'') {
                p->quote = (char)c;
            } else if (c == '>') {
                p->in_tag = false;
                if (p->tag_bytes < sizeof(p->tag) && !tag(p, base)) { return false; }
                continue;
            }
            if (p->tag_bytes < sizeof(p->tag)) { p->tag[p->tag_bytes++] = (char)c; }
            if (p->tag_bytes == 3 && !memcmp(p->tag, "!--", 3)) {
                p->comment = true;
                p->tag_bytes = 0;
            }
        } else if (p->entity_bytes) {
            if (p->entity_bytes < sizeof(p->entity) && isalnum(c)) {
                p->entity[p->entity_bytes++] = (char)c;
                continue;
            }
            const char *name = p->entity + 1;
            size_t n = p->entity_bytes - 1;
            char decoded = equal(name, n, "amp") ? '&'
                : equal(name, n, "lt")           ? '<'
                : equal(name, n, "gt")           ? '>'
                : equal(name, n, "quot")         ? '"'
                : equal(name, n, "nbsp")         ? ' '
                                                 : 0;
            if (c == ';' && decoded) {
                p->entity_bytes = 0;
                if (!character(p, (unsigned char)decoded)) { return false; }
                continue;
            }
            for (size_t j = 0; j < p->entity_bytes; ++j) {
                if (!character(p, (unsigned char)p->entity[j])) { return false; }
            }
            p->entity_bytes = 0;
            --i;
        } else if (c == '<') {
            p->in_tag = true;
            p->tag_bytes = 0;
        } else if (!p->hidden && c == '&') {
            p->entity[0] = '&';
            p->entity_bytes = 1;
        } else if (!character(p, c)) {
            return false;
        }
    }
    return true;
}
static bool
fetch(const char *address, unsigned port, const char *host, char *path, struct tls13_roots *roots, bool color)
{
    struct tls_net tcp = {0};
    if (roots) {
        struct uos_utc_time time;
        if (uos_utc_time(&time)) { return false; }
        roots->now = time.unix_seconds;
    }
    if (!tls_net_connect(&tcp, address, host, port, uos_time_ms() + 75000)) { return false; }
    struct tls13_channel tls;
    struct tls13_io transport = tls_net_io(&tcp);
    enum tls13_auth_result auth;
    if (roots && tls13_connect_http(&tls, &transport, host, NULL, NULL, roots, &auth) != TLS13_CLIENT_OK) {
        tls_net_close(&tcp);
        return false;
    }
    struct http_net net = {&tcp, roots ? &tls : NULL};
    struct http1_io io = http_net_io(&net);
    struct http1_message reply;
    memset(&page, 0, sizeof(page));
    page.line = true;
    bool ok = http1_get(&io, host, path, true) && http1_headers(&io, &reply, false) == 1 && reply.status == 200;
    int64_t mode = ok && color ? text_ansi_begin() : -1;
    page.ansi = mode >= 0;
    ok = ok && http1_body(&io, &reply, body, path);
    if (page.heading) { (void)literal(&page, "\033[0m"); }
    ok = newline(&page) && flush(&page) && ok;
    if (mode >= 0 && uos_terminal_set_mode((unsigned)mode)) { ok = false; }
    if (roots) { (void)tls13_close(&tls); }
    tls_net_close(&tcp);
    return ok;
}
int app_main(void)
{
    char address[40], port[6], host[254], path[HTTP1_PATH_MAX], previous[HTTP1_PATH_MAX] = "", arg[256], command[32];
    int64_t argc = uos_argc();
    bool once = argc >= 2 && uos_arg(1, arg, sizeof(arg)) > 0 && !strcmp(arg, "-1");
    unsigned first = once ? 2 : 1;
    unsigned peer_port;
    if ((argc != first + 4 && argc != first + 5) || uos_arg(first, address, sizeof(address)) <= 0 ||
        uos_arg(first + 1, port, sizeof(port)) <= 0 || !text_count(port, 65535, &peer_port) || !peer_port ||
        uos_arg(first + 2, host, sizeof(host)) <= 0 || uos_arg(first + 3, path, sizeof(path)) <= 0 || path[0] != '/') {
        uos_puts("Usage: ubrowse [-1] ADDRESS|dns:SERVER[:PORT] PORT HOST PATH [ROOT.DER|system]\n");
        return 2;
    }
    bool secure = argc == first + 5;
    static unsigned char anchors[TLS13_BUNDLE_MAX];
    struct tls13_certificate root[TLS13_CERT_CHAIN_MAX];
    struct tls13_roots roots = {.anchors = root};
    if (secure) {
        struct uos_utc_time time;
        if (uos_arg(first + 4, arg, sizeof(arg)) <= 0 || uos_utc_time(&time)) { return 1; }
        size_t bytes;
        bool system = !strcmp(arg, "system");
        if (tls_file(system ? TLS13_BUNDLE_PATH : arg, anchors, system ? sizeof(anchors) : PINNED_CERT_MAX, &bytes)) {
            if (system) {
                roots.count = x509_read_bundle(anchors, bytes, time.unix_seconds, root);
            } else {
                root[0] = (struct tls13_certificate){anchors, bytes};
                roots.count = 1;
            }
        }
        if (!roots.count) {
            uos_puts("HTTPS root trust unavailable.\n");
            return 1;
        }
    }
    for (;;) {
        bool ok = fetch(address, peer_port, host, path, secure ? &roots : NULL, !once);
        if (!ok) { uos_puts("ubrowse: request failed\n"); }
        if (once) { return ok ? 0 : 1; }
        for (;;) {
            uos_puts("browse [link number, b, r, q]> ");
            if (uos_readline(command, sizeof(command)) < 0 || !strcmp(command, "q")) { return 0; }
            if (!strcmp(command, "r")) { break; }
            if (!strcmp(command, "b") && *previous) {
                (void)strlcpy(arg, path, sizeof(arg));
                (void)strlcpy(path, previous, sizeof(path));
                (void)strlcpy(previous, arg, sizeof(previous));
                break;
            }
            unsigned index;
            if (text_count(command, page.links, &index) && index) {
                (void)strlcpy(previous, path, sizeof(previous));
                (void)strlcpy(path, page.target[index - 1], sizeof(path));
                break;
            }
        }
    }
}
