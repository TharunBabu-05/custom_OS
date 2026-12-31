# Process timers

An app or supervised service can open up to 64 timers, subject to the
64 slots shared by all processes. Each handle belongs to the process
that opened it, and a closed handle stays invalid when its slot is reused.
Process stops and successful image replacements release every timer owned
by that process. A failed image load keeps its timers.

The runtime exposes `uos_timer_open`, `uos_timer_arm`, `uos_timer_arm_at`,
`uos_timer_info`, `uos_timer_read`, `uos_timer_disarm`, and `uos_timer_close`
through syscall 97. The original operations use milliseconds and
`uos_time_ms`. `uos_timer_arm_us`, `uos_timer_arm_at_us`, and
`uos_timer_info_us` use microseconds and `uos_time_us`. Both APIs
operate on the same handles. A millisecond query rounds fractional
milliseconds up, including the interval of a timer armed in microseconds.
Future deadlines can be up
to one hour ahead. A past absolute deadline becomes ready immediately.
An interval of zero gives a one-shot timer. A positive interval of up
to one hour repeats at the scheduled cadence. Missed periods accumulate
in the expiration count. Rearming and disarming clear unread counts.

`UOS_EVENT_TIMER` can share an event set with a child, signal, or IPC
source. READ means at least one expiration is pending. HANGUP means the
handle is closed or belongs to a different process. A readiness check
leaves the pending count available for `uos_timer_read`, which consumes
the count or returns `UOS_EAGAIN` when empty. Apps can also opt in to
`UOS_SIGALRM` with `uos_timer_notify`. The signal can wake
`uos_signal_wait` or interrupt a blocked sleep. Repeated notifications
coalesce while the expiration count remains available through the timer.

`uos_time_us()` reads the same monotonic counter in microseconds. It can
run on a worker CPU. `uos_sleep_us()` sets a scheduler deadline rounded up
to the next counter tick and accepts up to 1,000,000 microseconds. A zero
delay yields. Wakeup latency still depends on scheduling and interrupt load.
`run /boot/TMRCHK.ELF clock` checks monotonicity, range and the sleep bound.
`run /boot/TMRCHK.ELF capacity` checks all 64 shared timer slots in an otherwise
idle guest. The default timer test can run in multiple processes concurrently.

On the boot CPU, the scheduler also arms the physical timer for the
earliest process deadline while foreground EL0 work is runnable. This
includes sleeps, timed waits, process budgets, and the earliest armed timer
from a deadline heap. The comparison rounds up to a counter tick.
A deadline interrupt refreshes waiters and can dispatch a newly runnable
task. Periodic scheduling still uses a 100 Hz tick.
`deadlineinfo` reports active comparator selections, expiries, expiries
handled before the next periodic tick and maximum interrupt lateness in
counter ticks separately from idle deadline statistics.
The round-based multicore scheduler still handles blocked tasks at round
boundaries. [Arm Generic Timer guide](https://developer.arm.com/documentation/102379/latest/)

`run /boot/TMRCHK.ELF active` measures eight 1.5 ms sleeps with a competing
EL0 spinner. The check verifies the lower bound and cleanup. The measured
maximum includes dispatch delays and depends on hardware and load.

`run /boot/TMRCHK.ELF notify` checks sleep interruption, signal wait,
retention of the unread expiration count, and disabling notifications.
`run /boot/TMRCHK.ELF micro` checks relative and absolute microsecond
arms, expiration, and compatibility with the original timer queries.

## Pi 5 acceptance

Power off the Pi and connect its boot pendrive. From the project directory
in Windows PowerShell, preview and apply the update.

```powershell
$pkg = 'build/rpi5-header/OurOS-Pi5-header-rtc-alarms-boot-update.zip'
$volumes = @([IO.DriveInfo]::GetDrives() | Where-Object { $_.IsReady -and $_.VolumeLabel -eq 'OUROSBOOT' })
if ($volumes.Count -ne 1) { throw 'Connect exactly one OUROSBOOT pendrive.' }
$boot = $volumes[0].Name
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $pkg
if ($LASTEXITCODE -eq 0) {
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory $boot -Package $pkg -Apply
}
```

Safely eject and boot the pendrive. Run these at `user:/$`. Wait for each
prompt before sending the next line.

```text
tmrchk
tmrchk once 75 | cat
tmrchk notify
tmrchk micro
tmrchk fault
bg 1 /boot/TMRCHK.ELF hold
waitall
exit
```

Expect the timer check to pass and the one-shot demo to report at least
75 ms. The deliberately faulting app exits with code 125. The background
app reaches its process deadline and exits with code 124.

Run these at the kernel monitor.

```text
timerobjects
svc start -n timers /boot/TMRCHK.ELF hold
timerobjects
svc restart timers
timerobjects
svc stop timers
timerobjects
fileinfo
storagetest
datacheck
```

The timer counts should be 0, 1, 1, and 0. The final storage checks
should pass and the open file count should be zero.

Native tests cover timer arithmetic, quotas, ownership, and handle reuse.
Both QEMU profiles passed the timer and existing event-wait suites.
The 75 ms one-shot measured 79 ms on Cortex-A53 and 82 ms on Cortex-A76.
Both profiles returned to zero timers after service shutdown.
The Pi measured 75 ms for the one-shot. The service ran with one timer
before and after restart and released it at shutdown.
[Phase 50 Pi capture](../proofs/pi5-user-timers-2026-11-26.txt)

The [deadline and microSD capture](../proofs/pi5-timer-deadlines-and-sd-2026-11-29.txt)
records alarm delivery, eight early deadline IRQs, and zero timers after
the apps exited.
The subsequent Pi UART check also passed `tmrchk micro` and `tmrchk notify`
and returned to zero timer objects.
