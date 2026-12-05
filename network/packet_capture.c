#include "packet_capture.h"
#include "cpu.h"
#include "irq.h"
#include "probe_vm.h"
#include "smp_lock.h"
#include <string.h>

enum { PACKET_QUEUE=16 };
static struct smp_lock lock;
static struct probe_program filter;
static struct uos_capture_record queue[PACKET_QUEUE];
static uint64_t owner;
static unsigned active,head,used,dropped;

static bool acquire(unsigned slot)
{
    return slot<SMP_LOCK_SLOTS && smp_lock_acquire(&lock,slot,timer_ticks(),timer_frequency()/1000+1);
}

int64_t packet_capture_start(uint64_t who,const void *code,size_t bytes)
{
    struct probe_program program={0};
    if (!who || (bytes && !probe_decode(code,bytes,&program))) { return UOS_ERROR; }
    uint64_t irq=irq_save();
    if (!acquire(SMP_LOCK_BOOT)) { irq_restore(irq);return UOS_EBUSY; }
    int64_t result=UOS_EBUSY;
    if (!owner) {
        owner=who;
        filter=program;
        head=used=dropped=0;
        __atomic_store_n(&active,1,__ATOMIC_RELAXED);
        result=0;
    }
    smp_lock_release(&lock,SMP_LOCK_BOOT);
    irq_restore(irq);
    return result;
}

int64_t packet_capture_read(uint64_t who,struct uos_capture_record *record)
{
    uint64_t irq=irq_save();
    if (!acquire(SMP_LOCK_BOOT)) { irq_restore(irq);return UOS_EAGAIN; }
    int64_t result=UOS_EACCES;
    if (who==owner && who) {
        result=UOS_EAGAIN;
        if (used) {
            *record=queue[head];
            head=(head+1)%PACKET_QUEUE;
            --used;
            result=0;
        }
    }
    smp_lock_release(&lock,SMP_LOCK_BOOT);
    irq_restore(irq);
    return result;
}

int64_t packet_capture_stop(uint64_t who)
{
    if (!__atomic_load_n(&active,__ATOMIC_RELAXED)) { return UOS_EACCES; }
    uint64_t irq=irq_save();
    if (!acquire(SMP_LOCK_BOOT)) { irq_restore(irq);return UOS_EBUSY; }
    int64_t result=UOS_EACCES;
    if (who==owner && who) {
        __atomic_store_n(&active,0,__ATOMIC_RELAXED);
        owner=0;
        result=dropped;
        memset(queue,0,sizeof(queue));
        memset(&filter,0,sizeof(filter));
    }
    smp_lock_release(&lock,SMP_LOCK_BOOT);
    irq_restore(irq);
    return result;
}

void packet_capture_frame(unsigned direction,unsigned type,const void *frame,size_t bytes)
{
    if (!__atomic_load_n(&active,__ATOMIC_RELAXED)) { return; }
    unsigned slot=smp_current_slot();
    uint64_t irq=irq_save();
    if (!acquire(slot)) { irq_restore(irq);return; }
    uint64_t counters[PROBE_COUNTERS]={1};
    if (owner && filter.count) {
        struct probe_context context={.field={type,bytes,direction}};
        counters[0]=0;
        probe_run(&filter,&context,counters);
    }
    if (owner && counters[0]) {
        if (used==PACKET_QUEUE) {
            if (dropped<UINT32_MAX) { ++dropped; }
        } else {
            uint64_t ticks=timer_ticks(),hz=timer_frequency();
            unsigned length=bytes>UOS_CAPTURE_SNAP ? UOS_CAPTURE_SNAP : (unsigned)bytes;
            struct uos_capture_record *record=&queue[(head+used++)%PACKET_QUEUE];
            *record=(struct uos_capture_record){
                .time_us=hz ? ticks/hz*1000000+(ticks%hz)*1000000/hz : 0,
                .captured=length,.original=(uint32_t)bytes
            };
            memcpy(record->frame,frame,length);
        }
    }
    smp_lock_release(&lock,slot);
    irq_restore(irq);
}
