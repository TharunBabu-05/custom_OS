# Developer tools in OurOS

## Split terminal sessions

In an OurOS shell with a random source available, start a multiplexer server:

```text
bg 300 umux serve
```

Run the `umux attach` command printed by the server. Keep the token private.
The server owns the PTYs and scrollback until you stop it, the job times out,
or the owning shell exits. Detaching returns you to that shell. Attach with the
same token to resume the same panes.

Press **Ctrl+B**, then one key.

| Key | Action |
| --- | --- |
| `%` | Split left and right |
| `"` | Split top and bottom |
| `1`, `2` | Focus a pane |
| `[`, `]` | Browse older or newer scrollback |
| `/` | Search the focused pane |
| `d` | Detach |
| `q` | Stop the session and close both panes |

Each pane keeps 64 lines. The display renders shell text with ANSI cursor
positioning. It strips terminal control sequences from pane output.

## Core dumps and syscall tracing

Run `crash on` at the monitor to record subsequent faults, then return to the
shell with `appshell`. Images built with `-CrashSymbols` include compact symbol
tables. The analyzer uses the executable name recorded in new EL0 dumps to
find its symbols and can also read a matching ELF with a symbol table.

```text
ucrash /data/user.core -i
ucrash /data/kernel.core all
ucrash /data/kernel.core mem=x0
ustrace /boot/SLEEP.ELF 25
```

Use `summary`, `regs`, `bt`, `maps`, or `all` at the analyzer prompt. The
map includes the segments present in the core. Use symbols from the exact
kernel that produced the dump. The kernel symbol file on a Pi image describes
its Pi kernel.

`ustrace` starts a child with the existing debugger permissions. It shows
syscall names, raw argument values, results, and elapsed time in microseconds,
including time blocked in a syscall. Program exit has no syscall return.

## Ethernet capture

```text
upcap /data/test.pcap 10 ip
```

The capture command requires UID 0 and network permission. It records both
directions through the Ethernet driver hooks and writes a standard Ethernet
PCAP with up to 384 bytes per frame. Use `ip`, `ipv6`, or `arp` to select an
EtherType, or omit the filter to capture all types. A verified probe program
can also filter on EtherType, frame length, and direction. It accepts a frame
by incrementing counter zero. The reader reports queue drops and uses
boot-relative timestamps when UTC is unavailable.

## Cluster verification on Windows

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-cluster.ps1 -Prepare -Fixtures build/cluster-fixtures
```

Build a v5 scratch image with those files as `-TestBootFile` inputs and with
`-CrashSymbols`, then pass that image to the runner.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-cluster.ps1 -Image $image -Fixtures build/cluster-fixtures
```

The suite uses two guests for encrypted SSH and tunnel flows, three for Raft
leader loss and recovery, and a guest with host clients for HTTP and TLS. It
also opens and decodes a guest-written capture independently on the host.
The synthetic capture is saved as `build/handoff-test/cluster-ssh.pcap`.
