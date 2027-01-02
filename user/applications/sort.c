/* sort [-bfnrsu] [-t SEP] [-k POS1[,POS2]]... [file|-] (tasks 431, 695):
 * a stable merge sort of at most 32768 bytes or 1024 lines, ordered as GNU
 * sort orders them in the C locale (see sortkey.h). */
#include "elf_app.h"
#include "sortkey.h"
#include "text_io.h"

enum { SORT_BYTES = 32768, SORT_LINES = 1024 };
struct sort_record {
    uint16_t offset, bytes;
};
struct sort_input {
    unsigned char data[SORT_BYTES];
    struct sort_record records[SORT_LINES];
    uint32_t index[SORT_LINES], temp[SORT_LINES];
    struct sk_order order;
};

static int compare(void *context, uint32_t a, uint32_t b)
{
    const struct sort_input *input = context;
    struct sort_record left = input->records[a], right = input->records[b];
    return sk_compare(
        &input->order, (const char *)input->data + left.offset, left.bytes, (const char *)input->data + right.offset,
        right.bytes);
}

static int sorted(struct text_reader *reader, struct sort_input *input)
{
    unsigned char line[TEXT_LINE_BYTES];
    size_t bytes, used = 0;
    unsigned count = 0;
    bool newline;
    int status;
    while ((status = text_read_line(reader, line, &bytes, &newline)) > 0) {
        if (count == SORT_LINES || bytes + newline > SORT_BYTES - used) {
            uos_puts("sort: input exceeds 32768 bytes or 1024 lines\n");
            return 2;
        }
        input->index[count] = count;
        input->records[count++] = (struct sort_record){(uint16_t)used, (uint16_t)bytes};
        for (size_t i = 0; i < bytes; ++i) { input->data[used + i] = line[i]; }
        used += bytes + newline;
    }
    if (status) { return text_line_error("sort", status); }
    sk_merge_sort(input->index, input->temp, count, compare, input);
    for (unsigned i = 0; i < count; ++i) {
        /* -u keeps the first line of each run that compares equal. */
        if (input->order.unique && i && !compare(input, input->index[i - 1], input->index[i])) { continue; }
        struct sort_record record = input->records[input->index[i]];
        if (!text_write(input->data + record.offset, record.bytes) || !text_write("\n", 1)) { return 2; }
    }
    return 0;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    static struct sk_order order;
    static char args[8][128];
    sk_init(&order);
    unsigned file = 0, count = argc < 8 ? (unsigned)argc : 8;
    const char *error = 0;
    for (unsigned at = 1; at < count; ++at) {
        if (uos_arg(at, args[at], sizeof(args[at])) < 0) { error = "argument too long"; }
    }
    for (unsigned at = 1; at < count && !error; ++at) {
        if (args[at][0] != '-' || !args[at][1]) {
            if (file) { error = "extra operand"; }
            file = at;
            continue;
        }
        bool took;
        error = sk_argument(&order, args[at], at + 1 < count ? args[at + 1] : 0, &took);
        at += took;
    }
    if (error || argc > 8) {
        if (error) {
            uos_puts("sort: ");
            uos_puts(error);
            uos_puts("\n");
        }
        uos_puts("Usage: sort [-bfnrsu] [-t SEP] [-k POS1[,POS2]]... [file|-]\n");
        return 2;
    }
    sk_finish(&order);
    struct text_reader reader = {.input = text_open_input(file)};
    if (reader.input < 0) {
        uos_puts("sort: cannot open input\n");
        return 2;
    }
    unsigned pages = (sizeof(struct sort_input) + APP_PAGE_BYTES - 1) / APP_PAGE_BYTES;
    int64_t storage = uos_alloc_pages(pages);
    if (storage <= 0) {
        uos_puts("sort: cannot allocate input buffer\n");
        return file_input_finish(reader.input, 2);
    }
    struct sort_input *input = (void *)(uintptr_t)storage;
    input->order = order;
    int result = sorted(&reader, input);
    if (uos_free_pages(input)) { result = 2; }
    return file_input_finish(reader.input, result);
}
