
#include "vector_path.h"

enum { MAX_EDGES = 192, MAX_POINTS = 256, SUBPIXEL = 16 };
struct point {
    int x, y;
};
struct edge {
    struct point a, b;
};
struct path {
    struct edge edge[MAX_EDGES];
    unsigned count;
};

static struct point mix(struct point a, struct point b, int t)
{ return (struct point){(a.x * (256 - t) + b.x * t + 128) / 256, (a.y * (256 - t) + b.y * t + 128) / 256}; }

static struct point point(struct ui_rect box, int x, int y)
{ return (struct point){box.w * x * SUBPIXEL / 256, box.h * y * SUBPIXEL / 256}; }

static bool add(struct path *path, struct point a, struct point b)
{
    if (a.y == b.y) { return true; }
    if (path->count == MAX_EDGES) { return false; }
    if (a.y > b.y) {
        struct point temp = a;
        a = b;
        b = temp;
    }
    path->edge[path->count++] = (struct edge){a, b};
    return true;
}

static bool
curve(struct path *path, struct point a, struct point b, struct point c, struct point d, bool cubic, int segments)
{
    struct point previous = a;
    for (int i = 1; i <= segments; ++i) {
        int t = i * 256 / segments;
        struct point ab = mix(a, b, t), bc = mix(b, c, t), next = mix(ab, bc, t);
        if (cubic) { next = mix(next, mix(bc, mix(c, d, t), t), t); }
        if (!add(path, previous, next)) { return false; }
        previous = next;
    }
    return true;
}

static bool build(struct path *path, struct ui_rect box, const struct vector_step *steps, unsigned count)
{
    struct point pen = {0}, start = {0};
    bool opened = false;
    int segments = box.w > box.h ? box.w / 3 + 4 : box.h / 3 + 4;
    if (segments > 24) { segments = 24; }
    for (unsigned i = 0; i < count; ++i) {
        const struct vector_step *s = &steps[i];
        const int coords[] = {s->x1, s->y1, s->x2, s->y2, s->x3, s->y3};
        for (unsigned j = 0; j < 6; ++j) {
            if (coords[j] < 0 || coords[j] > MAX_POINTS) { return false; }
        }
        struct point a = point(box, s->x1, s->y1), b = point(box, s->x2, s->y2), c = point(box, s->x3, s->y3);
        if (s->verb == VECTOR_MOVE) {
            if (opened && !add(path, pen, start)) { return false; }
            start = pen = a;
            opened = true;
        } else if (!opened) {
            return false;
        } else if (s->verb == VECTOR_LINE) {
            if (!add(path, pen, a)) { return false; }
            pen = a;
        } else if (s->verb == VECTOR_QUAD || s->verb == VECTOR_CUBIC) {
            bool cubic = s->verb == VECTOR_CUBIC;
            if (!curve(path, pen, a, b, c, cubic, segments)) { return false; }
            pen = cubic ? c : b;
        } else if (s->verb == VECTOR_CLOSE) {
            if (!add(path, pen, start)) { return false; }
            opened = false;
        } else {
            return false;
        }
    }
    return !opened || add(path, pen, start);
}

static unsigned scan(const struct path *path, int point_y, int crossings[MAX_EDGES])
{
    unsigned count = 0;
    for (unsigned i = 0; i < path->count; ++i) {
        struct point a = path->edge[i].a, b = path->edge[i].b;
        if (point_y < a.y || point_y >= b.y) { continue; }
        int x = a.x + (b.x - a.x) * (point_y - a.y) / (b.y - a.y);
        unsigned at = count++;
        while (at && crossings[at - 1] > x) {
            crossings[at] = crossings[at - 1];
            --at;
        }
        crossings[at] = x;
    }
    return count;
}

bool vector_fill(
    const struct ui *ui, struct ui_rect box, const struct vector_step *steps, unsigned count, uint32_t color)
{
    if (!ui || !ui->fill || !steps || !count || count > 64 || box.w < 1 || box.h < 1 || box.w > 128 || box.h > 128) {
        return false;
    }
    struct path path = {0};
    if (!build(&path, box, steps, count)) { return false; }
    struct ui_rect clip = ui_intersect(ui->clip, box);
    if (!clip.w || !clip.h) { return true; }
    for (int y = clip.y; y < clip.y + clip.h; ++y) {
        uint8_t coverage[128] = {0};
        for (int sy = 2; sy < SUBPIXEL; sy += 4) {
            int x_at[MAX_EDGES];
            unsigned edges = scan(&path, (y - box.y) * SUBPIXEL + sy, x_at), at = 0;
            for (int x = 0; x < clip.w; ++x) {
                for (int sx = 2; sx < SUBPIXEL; sx += 4) {
                    int px = (clip.x - box.x + x) * SUBPIXEL + sx;
                    while (at < edges && x_at[at] <= px) { ++at; }
                    coverage[x] += (uint8_t)(at & 1);
                }
            }
        }
        for (int x = 0; x < clip.w;) {
            unsigned alpha = (coverage[x] * 255 + 8) / 16;
            int end = x + 1;
            while (end < clip.w && coverage[end] == coverage[x]) { ++end; }
            if (alpha) { ui->fill((struct ui_rect){clip.x + x, y, end - x, 1}, color, alpha); }
            x = end;
        }
    }
    return true;
}

static bool space(char ch) { return ch == ' ' || ch == '\n' || ch == '\t' || ch == '\r'; }
static bool digit(char ch) { return ch >= '0' && ch <= '9'; }

bool vector_svg_path(const struct ui *ui, struct ui_rect box, const char *text, uint32_t color)
{
    if (!text) { return false; }
    struct vector_step steps[64];
    unsigned count = 0, arity = 0;
    enum vector_verb verb = VECTOR_MOVE;
    for (;;) {
        while (space(*text)) { ++text; }
        if (!*text) { break; }
        if (count == sizeof(steps) / sizeof(*steps)) { return false; }
        switch (*text) {
            case 'M':
                verb = VECTOR_MOVE;
                arity = 2;
                ++text;
                break;
            case 'L':
                verb = VECTOR_LINE;
                arity = 2;
                ++text;
                break;
            case 'Q':
                verb = VECTOR_QUAD;
                arity = 4;
                ++text;
                break;
            case 'C':
                verb = VECTOR_CUBIC;
                arity = 6;
                ++text;
                break;
            case 'Z':
            case 'z':
                verb = VECTOR_CLOSE;
                arity = 0;
                ++text;
                break;
            default:
                if (!arity || !digit(*text)) { return false; }
                break;
        }
        int value[6] = {0};
        for (unsigned i = 0; i < arity; ++i) {
            while (space(*text)) { ++text; }
            if (i && *text == ',') {
                ++text;
                while (space(*text)) { ++text; }
            }
            if (!digit(*text)) { return false; }
            do {
                value[i] = value[i] * 10 + (*text++ - '0');
                if (value[i] > MAX_POINTS) { return false; }
            } while (digit(*text));
        }
        steps[count++] = (struct vector_step){verb, value[0], value[1], value[2], value[3], value[4], value[5]};
        if (verb == VECTOR_MOVE) { verb = VECTOR_LINE; }
    }
    return vector_fill(ui, box, steps, count, color);
}

#define M(x, y) {VECTOR_MOVE, x, y, 0, 0, 0, 0}
#define L(x, y) {VECTOR_LINE, x, y, 0, 0, 0, 0}
#define Q(x, y, u, v) {VECTOR_QUAD, x, y, u, v, 0, 0}
#define Z {VECTOR_CLOSE, 0, 0, 0, 0, 0, 0}
static const struct vector_step terminal[] = {
    M(30, 40),
    L(226, 40),
    Q(244, 40, 244, 60),
    L(244, 208),
    Q(244, 226, 226, 226),
    L(30, 226),
    Q(12, 226, 12, 208),
    L(12, 60),
    Q(12, 40, 30, 40),
    Z,
    M(45, 82),
    L(64, 66),
    L(114, 120),
    L(64, 175),
    L(45, 159),
    L(80, 120),
    Z,
    M(121, 156),
    L(207, 156),
    L(207, 176),
    L(121, 176),
    Z};
static const struct vector_step folder[] = {M(12, 70),   Q(12, 49, 37, 49),   L(104, 49),  L(128, 72),
                                            L(218, 72),  Q(244, 72, 244, 93), L(244, 201), Q(244, 219, 223, 219),
                                            L(33, 219),  Q(12, 219, 12, 200), Z,           M(30, 103),
                                            L(226, 103), L(226, 113),         L(30, 113),  Z};
static const struct vector_step file[] = {
    M(51, 13),
    L(159, 13),
    L(216, 74),
    L(216, 231),
    Q(216, 242, 201, 242),
    L(51, 242),
    Q(38, 242, 38, 228),
    L(38, 30),
    Q(38, 13, 51, 13),
    Z,
    M(153, 31),
    L(153, 82),
    L(200, 82),
    Z,
    M(67, 112),
    L(186, 112),
    L(186, 127),
    L(67, 127),
    Z,
    M(67, 153),
    L(170, 153),
    L(170, 169),
    L(67, 169),
    Z};
static const char settings[] = "M128,12 C192,12 244,64 244,128 244,192 192,244 128,244 "
                               "64,244 12,192 12,128 12,64 64,12 128,12 Z M128,75 C99,75 75,99 75,128 "
                               "75,157 99,181 128,181 157,181 181,157 181,128 181,99 157,75 128,75 Z";
static const struct vector_step cube[] = {
    M(128, 11), L(237, 65),  L(237, 184), L(128, 244), L(19, 184),  L(19, 65),  Z,           M(128, 34),
    L(48, 75),  L(128, 117), L(209, 75),  Z,           M(39, 93),   L(39, 173), L(117, 215), L(117, 134),
    Z,          M(217, 93),  L(139, 134), L(139, 215), L(217, 173), Z};

#define ICON(p) {p, sizeof(p) / sizeof(*(p))}
void vector_icon(const struct ui *ui, struct ui_rect r, enum desktop_icon icon, uint32_t color)
{
    static const struct {
        const struct vector_step *steps;
        unsigned count;
    } icons[] = {
        [DESKTOP_TERMINAL] = ICON(terminal),
        [DESKTOP_FOLDER] = ICON(folder),
        [DESKTOP_FILE] = ICON(file),
        [DESKTOP_CUBE] = ICON(cube)};
    if (icon == DESKTOP_SETTINGS) {
        (void)vector_svg_path(ui, r, settings, color);
    } else if ((unsigned)icon < sizeof(icons) / sizeof(icons[0])) {
        (void)vector_fill(ui, r, icons[icon].steps, icons[icon].count, color);
    }
}
