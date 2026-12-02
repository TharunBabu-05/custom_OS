#include "user.h"

enum { PAGE=4096, RW=UOS_READ|UOS_WRITE, ANON=UOS_MAP_PRIVATE|UOS_MAP_ANON };
static volatile uint32_t global=7;
struct worker {
    uint64_t pid,tid,stack,heap;
    uint32_t ready,command;
};

static int failure(unsigned line)
{
    char digits[12];
    unsigned end=sizeof(digits)-1;
    digits[end]=0;
    do { digits[--end]=(char)('0'+line%10);line/=10; } while (line);
    uos_puts("FAIL: THRCHK line ");uos_puts(digits+end);uos_puts("\n");
    return 1;
}
#define CHECK(test) do { if (!(test)) { return failure(__LINE__); } } while (0)

static uintptr_t thread_pointer(void)
{
    uintptr_t value;
    __asm__ volatile("mrs %0,tpidr_el0" : "=r"(value));
    return value;
}

static bool wait_change(volatile uint32_t *word)
{
    while (!__atomic_load_n(word,__ATOMIC_ACQUIRE)) {
        int64_t result=uos_word_wait(word,0,3000);
        if (result && result!=UOS_EAGAIN) { return false; }
    }
    return true;
}

static int worker(void *arg)
{
    struct worker *data=arg;
    volatile uint64_t local=0x31415926;
    if (thread_pointer()!=(uintptr_t)data || uos_getpid()!=(int64_t)data->pid ||
        uos_open("/boot/HELLO.ELF",UOS_READ)!=UOS_EACCES) { return 90; }
    data->tid=(uint64_t)uos_gettid();
    data->stack=(uintptr_t)&local;
    uint64_t fp=data->tid+100;
    __asm__ volatile("fmov d8,%0" :: "r"(fp) : "v8");
    __atomic_store_n(&data->ready,1,__ATOMIC_RELEASE);
    if (uos_word_wake(&data->ready,1)<0 || !wait_change(&data->command) || uos_sleep_ms(20)) { return 91; }
    uint64_t restored;
    __asm__ volatile("fmov %0,d8" : "=r"(restored));
    if (restored!=fp || thread_pointer()!=(uintptr_t)data || local!=0x31415926 || global!=29) { return 92; }
    volatile uint64_t *heap=(void *)(uintptr_t)data->heap;
    if (*heap!=global) { return 93; }
    *heap=61;
    return 17;
}

static int guard(void *arg)
{
    (void)arg;
    uintptr_t sp;
    __asm__ volatile("mov %0,sp" : "=r"(sp));
    uintptr_t top=(sp+PAGE-1)&~(uintptr_t)(PAGE-1);
    volatile uint32_t *page=(void *)(top-(UOS_THREAD_STACK_PAGES+1)*PAGE);
    return (int)*page;
}

static int revoked(void *arg)
{
    return uos_word_wait(arg,0,3000)==UOS_EFAULT ? 23 : 94;
}

static bool blocked(uint64_t tid)
{
    for (unsigned attempt=0;attempt<200;++attempt) {
        uint64_t cursor=0;
        do {
            struct uos_process_page page;
            if (uos_processes_page(&page,cursor)) { return false; }
            for (unsigned i=0;i<page.count;++i) {
                const struct uos_process_entry *row=&page.entries[i].process;
                if (row->pid==tid && row->state==UOS_PROCESS_WORD_WAIT) {
                    return (row->flags&UOS_PROCESS_THREAD)!=0;
                }
            }
            cursor=page.next_cursor;
        } while (cursor);
        if (uos_sleep_ms(5)) { return false; }
    }
    return false;
}

int app_main(void)
{
    CHECK(thread_pointer()==0 && uos_gettid()==uos_getpid());
    int64_t map=uos_mmap(0,PAGE,RW,ANON,0,0);
    CHECK(map>0);
    struct worker *data=(void *)(uintptr_t)map;
    if (uos_argc()>1) {
        int64_t orphan=uos_thread_create(revoked,&data->command,0);
        CHECK(orphan>0 && blocked((uint64_t)orphan));
        uos_puts("PASS: owner exited with a blocked thread.\n");
        return 0;
    }
    CHECK(uos_thread_create(0,0,0)==UOS_EFAULT);
    CHECK(uos_thread_join((uint64_t)uos_gettid())==UOS_ECHILD);
    CHECK(uos_word_wait(&data->command,0,0)==UOS_EFAULT);
    data[0].pid=data[1].pid=(uint64_t)uos_getpid();
    int64_t first=uos_thread_create(worker,&data[0],(uintptr_t)&data[0]);
    int64_t second=uos_thread_create(worker,&data[1],(uintptr_t)&data[1]);
    CHECK(first>0 && second>0 && first!=second);
    CHECK(wait_change(&data[0].ready) && wait_change(&data[1].ready));
    CHECK(data[0].tid==(uint64_t)first && data[1].tid==(uint64_t)second);
    CHECK((data[0].stack/PAGE)!=(data[1].stack/PAGE) && thread_pointer()==0);
    CHECK(uos_munmap((void *)(uintptr_t)(data[0].stack&~(uint64_t)(PAGE-1)),PAGE)==UOS_EBUSY);
    CHECK(uos_wait((uint64_t)first)==UOS_ERROR && uos_fork()==UOS_EBUSY);
    struct app_args empty={0};
    CHECK(uos_exec(&empty)==UOS_EBUSY);
    int64_t third=uos_thread_create(guard,0,0);
    CHECK(third>0 && uos_thread_create(guard,0,0)==UOS_ENOSPC);
    CHECK(uos_thread_join((uint64_t)third)==125 && uos_thread_join((uint64_t)third)==UOS_ECHILD);

    int64_t heap=uos_alloc_pages(1);
    CHECK(heap>0);
    volatile uint64_t *heap_words=(void *)(uintptr_t)heap;
    global=29;
    heap_words[0]=heap_words[1]=29;
    for (unsigned i=0;i<2;++i) {
        data[i].heap=(uint64_t)heap+i*sizeof(*heap_words);
        __atomic_store_n(&data[i].command,1,__ATOMIC_RELEASE);
        CHECK(uos_word_wake(&data[i].command,1)>=0);
    }
    CHECK(uos_thread_join((uint64_t)first)==17 && uos_thread_join((uint64_t)second)==17);
    CHECK(heap_words[0]==61 && heap_words[1]==61 && !uos_free_pages((void *)(uintptr_t)heap));
    CHECK(uos_thread_join((uint64_t)first)==UOS_ECHILD);
    data->ready=0;
    int64_t last=uos_thread_create(revoked,&data->ready,0);
    CHECK(last>0 && blocked((uint64_t)last));
    CHECK(!uos_munmap(data,PAGE) && uos_thread_join((uint64_t)last)==23);
    CHECK(uos_word_wake((void *)(uintptr_t)map,1)==UOS_EFAULT);
    uos_puts("PASS: shared threads, guarded stacks, per-thread registers, join and mapping revocation.\n");
    return 0;
}
