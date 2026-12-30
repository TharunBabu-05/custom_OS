/* Long kernel work while the caller waits (kernel plan task 526).
 *
 * A system call with a long computation (software P-256 today) hands it to
 * proc_compute(). The state is copied to the heap, the caller waits inside
 * the kernel (COMPUTE_WAIT), and the boot CPU's kernel loop runs the work
 * on the preemptible EL1 compute task (task_compute_step), so the timer
 * tick can switch back to user processes between steps instead of the
 * whole computation running with IRQs masked. When the work finishes the
 * result is copied back and the caller continues. If the caller died
 * meanwhile, the result is wiped and dropped. One job runs at a time; the
 * compute task is shared with file hash jobs. */
#include "process_internal.h"

struct compute_job {
    void (*run)(void *);
    void *caller_state;
    uint64_t owner;
    size_t bytes;
    _Alignas(16) unsigned char state[];
};

static struct compute_job *running_job;
uint64_t proc_compute_flags = ARCH_IRQ_MASKED_STATE; /* the kernel loop's saved IRQ state; masked until it runs */
static uint64_t jobs, inline_runs, steps;

bool proc_compute(struct process *p, struct exception_frame *f, void (*run)(void *), void *state, size_t bytes)
{
    if (running_job || proc_hash_computing || ARCH_IRQ_MASKED(proc_compute_flags) || !irq_timer_running() ||
        p->compute || !p->kstack_top) {
        ++inline_runs;
        return false;
    }
    struct compute_job *job = kmalloc(sizeof(*job) + bytes);
    if (!job) {
        ++inline_runs;
        return false;
    }
    *job = (struct compute_job){.run = run, .caller_state = state, .owner = p->owner, .bytes = bytes};
    proc_copy(job->state, state, bytes);
    p->compute = job;
    running_job = job;
    proc_set_status(p, COMPUTE_WAIT);
    if (!proc_kernel_wait(p, f)) {
        /* No kernel wait here after all: run it now, as before. */
        proc_set_status(p, READY);
        p->compute = NULL;
        running_job = NULL;
        crypto_wipe(job, sizeof(*job) + bytes);
        (void)kfree(job);
        ++inline_runs;
        return false;
    }
    return true;
}

void proc_service_compute(uint64_t flags)
{
    struct compute_job *job = running_job;
    if (!job || proc_hash_computing) { return; }
    ++steps;
    if (!task_compute_step(job->run, job->state, flags)) { return; }
    running_job = NULL;
    ++jobs;
    struct process *p = proc_task(job->owner, true);
    if (p && p->compute == job) {
        p->compute = NULL;
        if (p->status == COMPUTE_WAIT) {
            /* The waiting handler's stack, and so caller_state, is intact. */
            proc_copy(job->caller_state, job->state, job->bytes);
            proc_wait_complete(p, 0);
        }
    }
    crypto_wipe(job, sizeof(*job) + job->bytes);
    (void)kfree(job);
}

bool proc_compute_pending(void) { return running_job != NULL; }

void process_compute_info(void)
{
    console_write("Kernel compute jobs: completed=");
    console_u64(jobs);
    console_write(" steps=");
    console_u64(steps);
    console_write(" inline=");
    console_u64(inline_runs);
    console_write(running_job ? " running=yes\n" : " running=no\n");
}
