/* usudoku (task 702): 20 known puzzles, including hard ones, solve to the
 * solutions an independent exact-cover solver (Algorithm X, in Python)
 * found, and each is unique. Puzzles with several solutions, none, or
 * conflicting digits are reported as such. */
#include "sudoku.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static void grid_of(const char *text, uint8_t grid[SDK_CELLS])
{
    for (unsigned i = 0; i < SDK_CELLS; ++i) { grid[i] = text[i] == '.' ? 0 : (uint8_t)(text[i] - '0'); }
}

static const struct known {
    const char *name, *puzzle, *solution;
} known[] = {
    {"Wikipedia example", "530070000600195000098000060800060003400803001700020006060000280000419005000080079",
     "534678912672195348198342567859761423426853791713924856961537284287419635345286179"},
    {"Inkala 2012", "800000000003600000070090200050007000000045700000100030001000068008500010090000400",
     "812753649943682175675491283154237896369845721287169534521974368438526917796318452"},
    {"AI Escargot", "100007090030020008009600500005300900010080002600004000300000010040000007007000300",
     "162857493534129678789643521475312986913586742628794135356478219241935867897261354"},
    {"Easter Monster", "100000002090400050006000700050903000000070000000850040700000600030009080002000001",
     "174385962293467158586192734451923876928674315367851249719548623635219487842736591"},
    {"Golden Nugget", "000000039000001005003050800008090006070002000100400000009080050020000600400700000",
     "751846239892371465643259871238197546974562318165438927319684752527913684486725193"},
    {"top95 1", "400000805030000000000700000020000060000080400000010000000603070500200000104000000",
     "417369825632158947958724316825437169791586432346912758289643571573291684164875293"},
    {"top95 2", "520006000000000701300000000000400800600000050000000000041800000000030020008700000",
     "527316489896542731314987562172453896689271354453698217941825673765134928238769145"},
    {"top95 3", "600000803040700000000000000000504070300200000106000000020000050000080600000010000",
     "617459823248736915539128467982564371374291586156873294823647159791385642465912738"},
    {"top95 4", "480300000000000071020000000705000060000200800000000000001076000300000400000050000",
     "487312695593684271126597384735849162914265837268731549851476923379128456642953718"},
    {"top95 5", "000014000030000200070000000000900030601000000000000080200000104000050600000708000",
     "962314857134587269578296413847962531651873942329145786285639174793451628416728395"},
    {"Project Euler 96 grid 01", "003020600900305001001806400008102900700000008006708200002609500800203009005010300",
     "483921657967345821251876493548132976729564138136798245372689514814253769695417382"},
    {"Project Euler 96 grid 02", "200080300060070084030500209000105408000000000402706000301007040720040060004010003",
     "245981376169273584837564219976125438513498627482736951391657842728349165654812793"},
    {"17 clues 1", "000000010400000000020000000000050407008000300001090000300400200050100000000806000",
     "693784512487512936125963874932651487568247391741398625319475268856129743274836159"},
    {"17 clues, anti-backtracking", "000000000000003085001020000000507000004000100090000000500000073002010000000040009",
     "987654321246173985351928746128537694634892157795461832519286473472319568863745219"},
    {"hard 1", "120300004350000100004000000005400200600070000000008090003100500000009070000060008",
     "126395784359847162874621953985416237631972845247538691763184529418259376592763418"},
    {"hard 2", "005300000800000020070010500400005300010070006003200080060500009004000030000009700",
     "145327698839654127672918543496185372218473956753296481367542819984761235521839764"},
    {"hard 3", "020403700000000032000000004040200070800050000000001000500000900030900007001008600",
     "925413786684579132317682594143296875869357241752841369576134928238965417491728653"},
    {"17 clues 2", "052400000000070100000000000000802000300000600090500000106030000000000089700000000",
     "652481937834679152971325864467812593315794628298563471186937245523146789749258316"},
    {"17 clues 3", "602050000000003040000000000430008000010000200000000700500270000000000081000600000",
     "682154379951763842374892165437528916816937254295416738568271493729345681143689527"},
    {"17 clues 4", "092300000000080100000000000107040000000000065800000000060502000400000700000900000",
     "792351648543786129681429537157648293924137865836295471368572914419863752275914386"},
};

struct sink {
    char data[512];
    size_t used;
};
static bool collect(void *context, const char *data, size_t bytes)
{
    struct sink *s = context;
    if (bytes > sizeof(s->data) - 1 - s->used) { return false; }
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    s->data[s->used] = 0;
    return true;
}

static uint32_t state = 702;
static uint32_t next_random(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static struct sdk_solver solver;

int main(void)
{
    uint8_t puzzle[SDK_CELLS], expected[SDK_CELLS], solution[SDK_CELLS];
    uint64_t most = 0;
    const char *hardest = "";
    for (size_t k = 0; k < sizeof(known) / sizeof(known[0]); ++k) {
        grid_of(known[k].puzzle, puzzle);
        grid_of(known[k].solution, expected);
        memset(solution, 0, sizeof(solution));
        unsigned count = sdk_solve(&solver, puzzle, 2, solution);
        char name[96];
        snprintf(name, sizeof(name), "%s solves uniquely", known[k].name);
        check(name, count == 1 && !memcmp(solution, expected, sizeof(solution)));
        snprintf(name, sizeof(name), "%s checks", known[k].name);
        check(name, sdk_check(puzzle, solution) && sdk_check(puzzle, expected));
        if (solver.guesses > most) {
            most = solver.guesses;
            hardest = known[k].name;
        }
    }
    printf("most guesses: %llu (%s)\n", (unsigned long long)most, hardest);

    /* Several solutions: an empty grid, and a puzzle with 17 digits that the
     * Python solver finds at least three solutions for. */
    memset(puzzle, 0, sizeof(puzzle));
    check("empty grid has many", sdk_solve(&solver, puzzle, 2, solution) == 2 && sdk_check(puzzle, solution));
    check("limit 1 stops at one", sdk_solve(&solver, puzzle, 1, solution) == 1);
    check("limit 0 means 1", sdk_solve(&solver, puzzle, 0, solution) == 1);
    grid_of("000006000059000008200008000045000000003000000006003054000325006000000000000000000", puzzle);
    check("17 digits, three solutions", sdk_solve(&solver, puzzle, 3, solution) == 3 && sdk_check(puzzle, solution));
    /* No solution although no digit repeats (Python's solver agrees). */
    grid_of("000005080000601043000000000010500000000106000300000005530000061000000004000000000", puzzle);
    check(
        "unsolvable without a conflict", !sdk_conflicts(puzzle, NULL) && sdk_solve(&solver, puzzle, 2, solution) == 0);

    /* Conflicting digits are found and described. */
    struct sdk_conflict c;
    grid_of(known[0].puzzle, puzzle);
    check("no conflict", !sdk_conflicts(puzzle, &c));
    puzzle[8] = 5; /* row 1 already has a 5 */
    check("row conflict", sdk_conflicts(puzzle, &c) && c.kind == 'r' && c.index == 1 && c.digit == 5);
    check("conflict unsolvable", sdk_solve(&solver, puzzle, 2, solution) == 0);
    grid_of(known[0].puzzle, puzzle);
    puzzle[9 * 8] = 6; /* column 1 already has a 6, row 9 has none */
    check("column conflict", sdk_conflicts(puzzle, &c) && c.kind == 'c' && c.index == 1 && c.digit == 6);
    grid_of(known[0].puzzle, puzzle);
    puzzle[9 * 7 + 7] = 2; /* box 9 already has a 2, its row and column have none */
    check("box conflict", sdk_conflicts(puzzle, &c) && c.kind == 'b' && c.index == 9 && c.digit == 2);
    puzzle[0] = 10;
    check("digit above 9", sdk_conflicts(puzzle, NULL) && sdk_solve(&solver, puzzle, 1, solution) == 0);

    /* Checking candidate solutions. */
    grid_of(known[0].puzzle, puzzle);
    grid_of(known[0].solution, expected);
    check("solution checks", sdk_check(puzzle, expected));
    expected[0] = 0;
    check("incomplete refused", !sdk_check(puzzle, expected) && sdk_filled(expected) == 80);
    grid_of(known[0].solution, expected);
    uint8_t t = expected[2];
    expected[2] = expected[3];
    expected[3] = t; /* 4 and 6 swapped within row 1: columns now repeat */
    check("swapped digits refused", !sdk_check(puzzle, expected));
    grid_of(known[0].solution, expected);
    memset(puzzle, 0, sizeof(puzzle));
    puzzle[0] = 1;
    check("given not kept refused", !sdk_check(puzzle, expected));

    /* Random puzzles cut from the known solutions: whatever solve returns
     * keeps the givens and is a valid grid, and a unique answer must be the
     * grid the puzzle was cut from. */
    unsigned unique = 0, several = 0;
    for (unsigned round = 0; round < 400; ++round) {
        const struct known *k = &known[round % (sizeof(known) / sizeof(known[0]))];
        grid_of(k->solution, expected);
        memcpy(puzzle, expected, sizeof(puzzle));
        unsigned blanks = 30 + next_random() % 45;
        for (unsigned b = 0; b < blanks; ++b) { puzzle[next_random() % SDK_CELLS] = 0; }
        unsigned count = sdk_solve(&solver, puzzle, 2, solution);
        bool ok = count >= 1 && sdk_check(puzzle, solution) && (count == 2 || !memcmp(solution, expected, SDK_CELLS));
        if (!ok) { printf("round %u: %u solutions\n", round, count); }
        check("random cut", ok);
        unique += count == 1;
        several += count == 2;
    }
    printf("random cuts: %u unique, %u with several solutions\n", unique, several);
    check("random cuts cover both outcomes", unique > 50 && several > 50);

    /* Reading puzzles: one line, a pretty grid with comments, two in one text. */
    struct sdk_reader reader;
    size_t used;
    sdk_reader_init(&reader);
    const char *line = "53..7....6..195....98....6.8...6...34..8.3..17...2...6.6....28....419..5....8..79\n";
    check("one-line read", sdk_read(&reader, line, strlen(line), &used, puzzle) == 1 && used == 81);
    grid_of(known[0].puzzle, expected);
    check("one-line cells", !memcmp(puzzle, expected, SDK_CELLS));
    check(
        "rest is empty",
        sdk_read(&reader, line + used, strlen(line) - used, &used, puzzle) == 0 && !sdk_reader_pending(&reader));
    struct sink out = {0};
    check("pretty format", sdk_format(expected, true, collect, &out));
    check(
        "pretty text",
        !strcmp(
            out.data,
            "5 3 . | . 7 . | . . .\n"
            "6 . . | 1 9 5 | . . .\n"
            ". 9 8 | . . . | . 6 .\n"
            "------+-------+------\n"
            "8 . . | . 6 . | . . 3\n"
            "4 . . | 8 . 3 | . . 1\n"
            "7 . . | . 2 . | . . 6\n"
            "------+-------+------\n"
            ". 6 . | . . . | 2 8 .\n"
            ". . . | 4 1 9 | . . 5\n"
            ". . . | . 8 . | . 7 9\n"));
    char text[1024];
    snprintf(
        text, sizeof(text), "# Wikipedia's puzzle, drawn\n%s# and Golden Nugget on one line\n%s # trailing\n", out.data,
        known[4].puzzle);
    sdk_reader_init(&reader);
    size_t at = 0;
    bool ok = sdk_read(&reader, text, strlen(text), &used, puzzle) == 1 && !memcmp(puzzle, expected, SDK_CELLS);
    at += used;
    grid_of(known[4].puzzle, expected);
    ok = ok && sdk_read(&reader, text + at, strlen(text) - at, &used, puzzle) == 1 &&
        !memcmp(puzzle, expected, SDK_CELLS);
    at += used;
    ok = ok && sdk_read(&reader, text + at, strlen(text) - at, &used, puzzle) == 0 && !sdk_reader_pending(&reader);
    check("pretty grid and comments read back", ok);
    /* Split into single bytes, the same. */
    sdk_reader_init(&reader);
    unsigned puzzles = 0;
    for (size_t i = 0; text[i]; ++i) { puzzles += sdk_read(&reader, text + i, 1, &used, puzzle) == 1; }
    check("byte by byte", puzzles == 2 && !memcmp(puzzle, expected, SDK_CELLS));
    sdk_reader_init(&reader);
    const char *bad = "53..7....\n6..195...x";
    check("bad character", sdk_read(&reader, bad, strlen(bad), &used, puzzle) == -1 && used == 19 && reader.line == 2);
    sdk_reader_init(&reader);
    check("short puzzle pending", sdk_read(&reader, "123", 3, &used, puzzle) == 0 && sdk_reader_pending(&reader));
    out.used = 0;
    grid_of(known[0].solution, expected);
    check(
        "line format",
        sdk_format(expected, false, collect, &out) &&
            !strcmp(out.data, "534678912672195348198342567859761423426853791713924856961537284287419635345286179\n"));

    printf("%u of %u sudoku cases passed\n", total - failed, total);
    return failed ? 1 : 0;
}
