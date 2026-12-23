#ifndef UCC_WORD
#define UCC_WORD long
#endif
int ucc_integer(char *source, UCC_WORD *value, int *size);

int lexical_check(void)
{
    UCC_WORD value;
    UCC_WORD maximum = 65535;
    int used;
    maximum = maximum * 65536 + 65535;
    if (ucc_integer("74rest", &value, &used) || value != 74 || used != 2) { return 1; }
    if (ucc_integer("0xAbC", &value, &used) || value != 2748 || used != 5) { return 2; }
    if (ucc_integer("4294967295", &value, &used) || value != maximum || used != 10) { return 3; }
    if (ucc_integer("4294967296", &value, &used) != 2 || used != 10) { return 4; }
    if (ucc_integer("0X", &value, &used) != 1 || used != 2) { return 5; }
    return 0;
}

#ifndef __OUROS_SELFHOST__
int main(void) { return lexical_check(); }
#endif
