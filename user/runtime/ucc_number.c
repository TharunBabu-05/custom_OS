/* This module and ucc_digit.c use UCC's own compilable C subset. */
#ifndef UCC_WORD
#define UCC_WORD long
#endif
int ucc_hex_digit(int ch);

int ucc_integer(char *source, UCC_WORD *value, int *size)
{
    int offset = 0;
    int base = 10;
    if (source[0] == '0' && (source[1] == 'x' || source[1] == 'X')) {
        offset = 2;
        base = 16;
    }
    int first = offset;
    UCC_WORD number = 0;
    UCC_WORD maximum = 65535;
    maximum = maximum * 65536 + 65535;
    int overflow = 0;
    int digit = ucc_hex_digit(source[offset]);
    while (digit >= 0 && digit < base) {
        if (number > (maximum - digit) / base) { overflow = 1; }
        if (!overflow) { number = number * base + digit; }
        offset = offset + 1;
        digit = ucc_hex_digit(source[offset]);
    }
    *size = offset;
    *value = number;
    if (offset == first) { return 1; }
    if (overflow) { return 2; }
    return 0;
}
