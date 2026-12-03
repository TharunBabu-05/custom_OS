# Scheduler verification

QEMU exercises the scheduler with four Cortex-A76 CPUs. The test boots a
read-only fixture, brings up virtio networking, runs the EL1 preemption check,
and launches one `RTCHK.ELF` instance on each CPU.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
$result = @(powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -BuildOnly -KeepBuildFiles)
$image = ($result | Where-Object { $_ -like 'IMAGE: *' } | Select-Object -Last 1) -replace '^IMAGE: ', ''
if (!$image) { throw 'Missing QEMU test image' }
python scripts/test-qemu-scheduler.py $image
```

At the monitor, `preempttest` runs guarded EL1 tasks and `taskinfo` reports
timer preemptions and deferrals. An interrupt frame stays on the task's private
stack until that task resumes. Nested guards defer the switch until the outer
guard ends. The test also exercises an EL1 priority-inheritance mutex.

Large foreground `FILEHASH` calls retain a read handle and private SHA state
across bounded scheduler slices. Driver reads stay serialized. The SHA
update runs on a guarded EL1 stack that the timer can interrupt and resume.
Other EL0 tasks can run before the caller receives its digest. The monitor,
general syscall bodies, and device drivers still use their existing
boot-CPU execution paths.

Tasks and threads can query or change scheduling through
`uos_sched_control()`. The C compatibility library also provides
`sched_getaffinity()` and `sched_setaffinity()`. Affinity selects eligible CPUs. A cpuset narrows the
current subtree and is inherited across spawn, fork, and thread creation.
Exec keeps both masks. An affinity change that would move an active deadline
reservation off its admitted CPU returns `UOS_EBUSY`.

In a multicore EL0 session, a deadline request carries runtime, relative
deadline, and period in microseconds. The scheduler admits reservations to
one CPU using the sum of runtime divided by relative deadline, capped at
80 percent per CPU. EDF orders runnable reservations by absolute deadline
and stops selecting a task once its budget is exhausted or its window closes.
Weighted tasks use the remaining time. Replenishment follows the original
period phase. The density test is a conservative admission rule for
partitioned EDF. [EDF density analysis](https://docs.kernel.org/scheduler/sched-deadline.html#schedulability-analysis-for-uniprocessor-systems)

`uos_pi_mutex` adds owner tracking and transitive priority donation to the
existing futex calls. It uses a writable address shared by threads in one
process. A waiting thread can receive `UOS_EOWNERDEAD` along with ownership
when the holder exits. The caller can repair the protected state and unlock.
Timed-out or canceled waiters stop donating priority.

The process inventory, mount reports, and QEMU routing table publish immutable
RCU snapshots. Dedicated CPU reader slots protect the old generation from
reuse until its readers leave. The host route fixture checks a deliberately
held grace period and publishes changed routes while four reader threads
perform lookups. The QEMU fixture reads the live views on all four CPUs.
[RCU publication and grace-period semantics](https://docs.kernel.org/RCU/Design/Requirements/Requirements.html)
