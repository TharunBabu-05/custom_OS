/* This translation unit uses the Microsoft x64 calling convention. */
#include "x86_uefi.h"
#include <stddef.h>
#include <stdbool.h>

extern const unsigned char x86_payload[],x86_payload_end[];
extern const unsigned char *const x86_payload_address;
typedef uint64_t status;
typedef status (*allocate_pages)(unsigned,unsigned,size_t,uint64_t *);
typedef status (*free_pages)(uint64_t,size_t);
typedef status (*get_memory_map)(size_t *,void *,size_t *,size_t *,uint32_t *);
typedef status (*exit_boot_services)(void *,size_t);
typedef status (*locate_protocol)(const void *,void *,void **);

struct boot_services {
    uint64_t header[3];
    void *raise_tpl,*restore_tpl;
    allocate_pages allocate;
    free_pages release;
    get_memory_map get_map;
    void *before_exit[21];
    exit_boot_services exit;
    void *before_locate[10];
    locate_protocol locate;
};
_Static_assert(offsetof(struct boot_services,exit)==232,"UEFI ExitBootServices offset");
_Static_assert(offsetof(struct boot_services,locate)==320,"UEFI LocateProtocol offset");
struct system_table {
    uint64_t header[3],vendor;
    uint32_t revision,pad;
    void *consoles[6],*runtime;
    struct boot_services *boot;
};
struct text_output { void *reset;status (*write)(void *,const uint16_t *); };
static void diagnostic(const struct system_table *table,const uint16_t *message)
{
    struct text_output *console=table->consoles[3];
    if (console) { (void)console->write(console,message); }
}

struct gop_info { uint32_t version,width,height,format,masks[4],stride; };
struct gop_mode { uint32_t maximum,current;const struct gop_info *info;size_t bytes;uint64_t base,size; };
struct gop { void *functions[3];const struct gop_mode *mode; };
static uint64_t memory_map[8192];
static struct x86_efi_handoff handoff;

static void get_framebuffer(const struct boot_services *boot)
{
    static const unsigned char guid[]={
        0xde,0xa9,0x42,0x90,0xdc,0x23,0x38,0x4a,0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a};
    struct gop *video=NULL;
    if (boot->locate(guid,NULL,(void **)&video) || !video || !video->mode) { return; }
    const struct gop_mode *mode=video->mode;
    const struct gop_info *info=mode->info;
    if (!info || mode->bytes<sizeof(*info) || !mode->base || !mode->size || info->format>1 ||
        !info->width || !info->height || info->stride<info->width ||
        info->height>mode->size/4/info->stride) { return; }
    handoff.framebuffer=mode->base;handoff.framebuffer_bytes=mode->size;
    handoff.width=info->width;handoff.height=info->height;handoff.stride=info->stride;
    handoff.format=info->format;
}

status efi_main(void *image,struct system_table *table)
{
    const status unsupported=UINT64_C(0x8000000000000003);
    const status invalid_parameter=UINT64_C(0x8000000000000002);
    const struct boot_services *boot=table->boot;
    uint64_t base=X86_LOAD_BASE,arena=UINT64_C(0xbfffffff),trampoline=0x8000,cr4;
    __asm__ volatile("mov %%cr4,%0":"=r"(cr4));
    size_t file=(uintptr_t)x86_payload_end-(uintptr_t)x86_payload;
    size_t length=X86_MEMORY_END-X86_LOAD_BASE,pages=(length+4095)/4096;
    if ((cr4&(1<<12)) || file>length || (uintptr_t)&handoff>UINT32_MAX-sizeof(handoff) ||
        (uintptr_t)memory_map>UINT32_MAX-sizeof(memory_map)) { return unsupported; }
    status result=boot->allocate(2,2,pages,&base);
    if (result) { diagnostic(table,u"OurOS: could not reserve kernel memory.\r\n");return result; }
    result=boot->allocate(1,2,X86_ARENA_BYTES/4096,&arena);
    if (result) {
        diagnostic(table,u"OurOS: could not reserve the kernel RAM arena.\r\n");
        boot->release(base,pages);return result;
    }
    result=boot->allocate(2,2,1,&trampoline);
    if (result) {
        diagnostic(table,u"OurOS: could not reserve the secondary CPU trampoline.\r\n");
        boot->release(arena,X86_ARENA_BYTES/4096);
        boot->release(base,pages);
        return result;
    }
    unsigned char *kernel=(void *)(uintptr_t)base;
    for (size_t i=0;i<file;++i) { kernel[i]=x86_payload_address[i]; }
    for (size_t i=file;i<length;++i) { kernel[i]=0; }
    handoff.arena=arena;
    get_framebuffer(boot);
    for (unsigned retry=0;retry<3;++retry) {
        size_t bytes=sizeof(memory_map),key,stride;
        uint32_t revision;
        result=boot->get_map(&bytes,memory_map,&key,&stride,&revision);
        if (result || revision!=1 || stride<sizeof(struct x86_efi_descriptor) || bytes%stride) {
            return result ? result : unsupported;
        }
        handoff.map=(uintptr_t)memory_map;handoff.map_bytes=bytes;handoff.descriptor_bytes=stride;
        result=boot->exit(image,key);
        if (!result) {
            typedef void (*kernel_entry)(const struct x86_efi_handoff *);
            ((kernel_entry)(uintptr_t)X86_EFI_ENTRY)(&handoff);
            __builtin_unreachable();
        }
        if (result!=invalid_parameter) { return result; }
    }
    return result;
}
