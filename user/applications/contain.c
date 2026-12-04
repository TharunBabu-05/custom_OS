#include "user.h"

int app_main(void)
{
    char root[256];
    int64_t argc=uos_argc();
    if (argc<3 || argc>APP_ARG_LIMIT || uos_arg(1,root,sizeof(root))<=0) {
        uos_puts("Usage: contain ROOT /PROGRAM.ELF [ARGS...]\n");return 2;
    }
    struct app_args args={0};
    for (unsigned i=2;i<(unsigned)argc;++i) {
        size_t room=sizeof(args.bytes)-args.used;
        int64_t n=uos_arg(i,args.bytes+args.used,room);
        if (n<0 || (size_t)n>=room || (i==2 && args.bytes[0]!='/')) { return 2; }
        args.offset[args.count++]=args.used;
        args.used+=(unsigned)n+1;
    }
    int64_t child=uos_clone_namespace(UOS_CLONE_NEWPID|UOS_CLONE_NEWNS|UOS_CLONE_NEWNET,root);
    if (child<0) { uos_puts("contain: namespace creation failed\n");return 1; }
    if (!child) {
        (void)uos_exec(&args);
        uos_puts("contain: could not start program inside root\n");return 126;
    }
    int64_t code=uos_wait((uint64_t)child);
    return code>=0 && code<=255 ? (int)code : 1;
}
