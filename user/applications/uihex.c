/* uihex [-i | -s | -b] [-B] [-a ADDRESS] [-f FILL] [-r BYTES] [FILE] (task 699):
 * converts Intel HEX or S-records (read either way) to Intel HEX (-i, the
 * default), S-records (-s) or binary (-b, gaps filled with FILL, 0xff by
 * default); with -B the input is binary, loaded at ADDRESS. -r sets the
 * data bytes of a record (16). Records keep their gaps and start address;
 * checksums, lengths and record types are checked. */
#include "file_input.h"
#include "hexrec.h"
#include "libc.h"
#include "text_io.h"

enum { UIHEX_PAGES = 256, UIHEX_SPAN = 16 << 20 };

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}
static int usage(void)
{
    uos_puts("Usage: uihex [-i | -s | -b] [-B] [-a ADDRESS] [-f FILL] [-r BYTES] [FILE]\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char output = 'i';
    bool binary_in = false;
    unsigned long address = 0, fill = 0xff, record_bytes = 16;
    unsigned at = 1;
    char arg[64];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) != 2 || arg[0] != '-') { break; }
        char option = arg[1];
        if (option == 'i' || option == 's' || option == 'b') {
            output = option;
        } else if (option == 'B') {
            binary_in = true;
        } else if ((option == 'a' || option == 'f' || option == 'r') && at + 1 < argc) {
            char *end;
            if (uos_arg(++at, arg, sizeof(arg)) <= 0) { return usage(); }
            unsigned long value = strtoul(arg, &end, 0);
            if (*end || (option == 'a' && value > 0xfffffffful) || (option == 'f' && value > 255) ||
                (option == 'r' && (!value || value > 255))) {
                return usage();
            }
            *(option == 'a' ? &address : option == 'f' ? &fill : &record_bytes) = value;
        } else {
            return usage();
        }
    }
    if (argc - at > 1 || (binary_in && output == 'b')) { return usage(); }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("uihex: cannot open input\n");
        return 1;
    }
    static struct hr_writer writer;
    enum hr_format format = output == 's' ? HR_SREC : HR_IHEX;
    unsigned char chunk[TEXT_IO_BYTES];
    int64_t n = 0;
    bool ok = true;
    if (binary_in) {
        /* Binary to records, streamed; S-records are as wide as the file's end needs. */
        struct uos_file_info info;
        uint64_t end = input > 0 && !uos_fstat((uint64_t)input, &info) ? address + info.bytes : 1ull << 32;
        hr_writer_init(&writer, format, (unsigned)record_bytes, hr_srec_width(end));
        ok = hr_write_begin(&writer, "", write_out, NULL);
        uint64_t offset = address;
        while (ok && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
            ok = hr_write_data(&writer, (uint32_t)offset, chunk, (size_t)n, write_out, NULL);
            if (!ok) { uos_puts("uihex: data past the 32-bit address space\n"); }
            offset += (uint64_t)n;
        }
        ok = ok && n == 0 && hr_write_end(&writer, false, 0, write_out, NULL);
        return file_input_finish(input, ok ? 0 : 1);
    }
    /* Records into an image of 4 KiB pages, then out in address order. */
    size_t bytes = UIHEX_PAGES * sizeof(struct hr_page);
    int64_t base = uos_mmap(0, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (base < 0) {
        uos_puts("uihex: out of memory\n");
        return file_input_finish(input, 1);
    }
    static struct hr_image image;
    static struct hr_reader reader;
    hr_image_init(&image, (struct hr_page *)(uintptr_t)base, UIHEX_PAGES);
    hr_reader_init(&reader);
    while (ok && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
        ok = hr_reader_feed(&reader, (const char *)chunk, (size_t)n, hr_image_put, &image);
    }
    ok = ok && n == 0 && hr_reader_end(&reader, hr_image_put, &image);
    if (!ok) {
        const char *error = reader.error ? reader.error : image.error ? image.error : "read failed";
        printf("uihex: line %lu: %s\n", reader.line_number, error);
        return file_input_finish(input, 1);
    }
    uint32_t low = 0;
    uint64_t end = 0;
    bool any = hr_image_range(&image, &low, &end);
    if (output == 'b') {
        if (any && end - low > UIHEX_SPAN) {
            uos_puts("uihex: the data spans over 16 MiB; -i or -s keep the gaps\n");
            return file_input_finish(input, 1);
        }
        ok = hr_image_binary(&image, (uint8_t)fill, write_out, NULL);
    } else {
        /* S-records are as wide as the data's end and the start address need. */
        uint64_t entry = reader.have_start ? reader.start + 1ull : 0, reach = any ? end : 0;
        hr_writer_init(&writer, format, (unsigned)record_bytes, hr_srec_width(reach > entry ? reach : entry));
        ok = hr_write_begin(&writer, reader.header, write_out, NULL) &&
            hr_image_emit(&image, &writer, write_out, NULL) &&
            hr_write_end(&writer, reader.have_start, reader.start, write_out, NULL);
    }
    return file_input_finish(input, ok ? 0 : 1);
}
