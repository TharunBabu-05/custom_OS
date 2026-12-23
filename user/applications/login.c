#include "text_io.h"
#include "crypto.h"

int app_main(void)
{
    if (uos_argc() == 1) {
        struct uos_credentials info;
        if (uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&info)) { return 1; }
        uos_puts("uid=");
        text_unsigned(info.uid);
        uos_puts(" gid=");
        text_unsigned(info.gid);
        uos_puts(" capabilities=");
        text_unsigned(info.capabilities);
        uos_puts("\n");
        return 0;
    }
    struct uos_login request = {0};
    if (uos_argc() != 2 || uos_arg(1, request.name, sizeof(request.name)) <= 0) {
        uos_puts("Usage: login [NAME]\n");
        return 2;
    }
    int64_t mode = uos_terminal_mode();
    if (mode < 0) { return 1; }
    for (unsigned i = 0; uos_terminal_set_mode(UOS_TTY_ICANON | UOS_TTY_ISIG | UOS_TTY_OPOST); ++i) {
        if (i == 20 || uos_sleep_ms(10)) { return 1; }
    }
    uos_puts("Password: ");
    char input[UOS_PASSWORD_MAX + 1];
    int64_t bytes = uos_readline(input, sizeof(input));
    uos_puts("\n");
    if (uos_terminal_set_mode((unsigned)mode) || bytes <= 0 || (uint64_t)bytes > sizeof(request.password)) {
        crypto_wipe(input, sizeof(input));
        return 1;
    }
    request.bytes = (uint32_t)bytes;
    for (unsigned i = 0; i < request.bytes; ++i) { request.password[i] = (unsigned char)input[i]; }
    crypto_wipe(input, sizeof(input));
    int64_t result = uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_LOGIN, (uintptr_t)&request);
    crypto_wipe(request.password, sizeof(request.password));
    if (result) {
        uos_puts("Authentication failed.\n");
        return 1;
    }
    static const char image[] = "/boot/SHELL.ELF\0--noprofile";
    struct app_args args = {.count = 2, .used = sizeof(image), .offset = {0, sizeof("/boot/SHELL.ELF")}};
    for (unsigned i = 0; i < sizeof(image); ++i) { args.bytes[i] = image[i]; }
    uos_puts("Authenticated session.\n");
    return uos_exec(&args) ? 1 : 0;
}
