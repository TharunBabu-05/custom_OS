/* ulife engine (task 671); see life.h. Self-contained. */
#include "life.h"

void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);

bool life_rule(struct life *l, const char *rule)
{
    uint16_t birth = 0, survive = 0;
    bool seen_b = false, seen_s = false;
    for (const char *p = rule; *p;) {
        char c = *p >= 'a' && *p <= 'z' ? (char)(*p - 32) : *p;
        if (c == '/') {
            ++p;
            continue;
        }
        if ((c != 'B' || seen_b) && (c != 'S' || seen_s)) { return false; }
        uint16_t *set = c == 'B' ? &birth : &survive;
        if (c == 'B') {
            seen_b = true;
        } else {
            seen_s = true;
        }
        for (++p; *p >= '0' && *p <= '8'; ++p) { *set |= (uint16_t)(1u << (*p - '0')); }
        if (*p && *p != '/') { return false; }
    }
    if (!seen_b || !seen_s) { return false; }
    l->birth = birth;
    l->survive = survive;
    return true;
}

void life_init(struct life *l, unsigned width, unsigned height, bool wrap)
{
    l->width = width > LIFE_MAX ? LIFE_MAX : width ? width : 1;
    l->height = height > LIFE_MAX ? LIFE_MAX : height ? height : 1;
    l->wrap = wrap;
    memset(l->cells, 0, sizeof(l->cells));
    if (!l->birth && !l->survive) {
        l->birth = 1u << 3;
        l->survive = 1u << 2 | 1u << 3;
    }
}

bool life_get(const struct life *l, unsigned x, unsigned y)
{ return x < l->width && y < l->height && l->cells[y * LIFE_MAX + x]; }

void life_set(struct life *l, unsigned x, unsigned y, bool alive)
{
    if (x < l->width && y < l->height) { l->cells[y * LIFE_MAX + x] = alive; }
}

void life_step(struct life *l)
{
    int w = (int)l->width, h = (int)l->height;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            unsigned n = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!dx && !dy) { continue; }
                    int nx = x + dx, ny = y + dy;
                    if (l->wrap) {
                        nx = (nx + w) % w;
                        ny = (ny + h) % h;
                    } else if (nx < 0 || ny < 0 || nx >= w || ny >= h) {
                        continue;
                    }
                    n += l->cells[ny * LIFE_MAX + nx];
                }
            }
            bool alive = l->cells[y * LIFE_MAX + x];
            l->next[y * LIFE_MAX + x] = (uint8_t)((alive ? l->survive : l->birth) >> n & 1);
        }
    }
    for (int y = 0; y < h; ++y) { memcpy(l->cells + y * LIFE_MAX, l->next + y * LIFE_MAX, (size_t)w); }
}

unsigned life_population(const struct life *l)
{
    unsigned n = 0;
    for (unsigned y = 0; y < l->height; ++y) {
        for (unsigned x = 0; x < l->width; ++x) { n += l->cells[y * LIFE_MAX + x]; }
    }
    return n;
}

bool life_load_rle(struct life *l, const char *text, size_t bytes, unsigned x0, unsigned y0)
{
    size_t i = 0;
    /* Comment lines (#) and the header line. */
    while (i < bytes) {
        if (text[i] == '#') {
            while (i < bytes && text[i] != '\n') { ++i; }
            ++i;
            continue;
        }
        size_t line = i;
        bool header = false;
        while (line < bytes && (text[line] == ' ' || text[line] == '\t')) { ++line; }
        if (line < bytes && text[line] == 'x') { header = true; }
        if (!header) { break; }
        size_t end = i;
        while (end < bytes && text[end] != '\n') { ++end; }
        for (size_t k = i; k + 4 < end; ++k) {
            if ((text[k] == 'r' || text[k] == 'R') && text[k + 1] == 'u' && text[k + 2] == 'l' && text[k + 3] == 'e') {
                size_t v = k + 4;
                while (v < end && (text[v] == ' ' || text[v] == '=')) { ++v; }
                char rule[32];
                size_t n = 0;
                while (v < end && n + 1 < sizeof(rule) && text[v] != ',' && text[v] != ' ' && text[v] != '\r') {
                    rule[n++] = text[v++];
                }
                rule[n] = 0;
                if (!life_rule(l, rule)) { return false; }
                break;
            }
        }
        i = end + 1;
    }
    unsigned x = x0, y = y0, count = 0;
    for (; i < bytes; ++i) {
        char c = text[i];
        if (c >= '0' && c <= '9') {
            count = count * 10 + (unsigned)(c - '0');
            if (count > LIFE_MAX * 2) { return false; }
            continue;
        }
        unsigned run = count ? count : 1;
        count = 0;
        if (c == 'b' || c == 'o') {
            for (unsigned k = 0; k < run; ++k, ++x) {
                if (x >= l->width || y >= l->height) { return false; }
                if (c == 'o') { l->cells[y * LIFE_MAX + x] = 1; }
            }
        } else if (c == '$') {
            y += run;
            x = x0;
        } else if (c == '!') {
            return true;
        } else if (c != '\n' && c != '\r' && c != ' ' && c != '\t') {
            return false;
        }
    }
    return false; /* no terminating '!' */
}
