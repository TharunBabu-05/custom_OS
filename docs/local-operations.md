# Local accounts, services and maintenance

## Account homes

`accountadd NAME UID GID CAPABILITY_MASK` creates `/data/home/NAME` on
an OurFS v7 volume with persistent ownership. The home belongs to the account
and has mode `0700`. Login sets both `HOME` and the initial directory to the
verified home. Use `accounthome NAME` to provision an existing account.
Older volumes without ownership keep their existing login behavior.

Account sessions use umask `077`. To share a file, an administrator can
create a separate directory with a shared GID and mode `0770`. A member can
create a file there and deliberately grant the group read access with
`OSCTL.ELF chmod 0640 PATH`. Whole-volume backups preserve the account
database and filesystem ownership. Protect those backups as private media.

## Service permissions

Use `svc matrix` to list the UID, GID, capability mask, TCP listen restriction,
interface/address family and umask of each service. For example,
`svc start -n web -m 2 -u webuser -p 7018 /boot/TCPSRV.ELF http 7018 /data`
runs with the account's UID and GID, requests networking, and permits
TCP listeners only on port 7018. The supervisor intersects `-m` with the
account's capabilities. File access follows the account's ownership and
group rules. Use `-b primary ADDRESS` or `-b secondary ADDRESS` to constrain
the existing TCP interface/address binding.

The security audit records rejected capabilities and unauthorized service
actions. `AUDITD.ELF dump` labels service and trust-rotation records.

## Signing-key transition

Save the current signer with `pkgtrust save`. Generate an overlap record
signed by both the current and replacement keys with
`scripts/build-repository.py` and its `--keep-old` option. Run
`pkgrotate stage /exchange/ROTATE.SIG` and check `pkgrotate status`.
`pkgrotate commit` revalidates the saved record before changing trust.

After accepting a release signed by the replacement key, stage and commit
a second record with a higher sequence and the retirement flag. The staged
retirement requires the replacement key to be trusted already. The audit
records the sequence and distinguishes staging, overlap commit and retirement.
A reboot between staging and commit preserves the pending record and the
active trust store. Existing single-command signed rotations remain available.

## Scheduled maintenance

- `maint scrub INTERVAL_SECONDS BUDGET_SECONDS` scans checked OurFS v7 in
  bounded steps. A concurrent mutation ends that pass and the next interval
  starts a fresh one.
- `maint rotate INTERVAL_SECONDS` rotates `/data/maintenance.log` to
  `/data/maintenance.prev`. The maintenance log records scrub outcomes.
- `svc sched INTERVAL_SECONDS BUDGET_SECONDS -n NAME [options] ELF [arguments]`
  schedules a supervised program. For a local backup, use
  `svc sched 3600 60 -n backup /boot/UBACKUP.ELF create /data/backups /data/home/alice current`.
  Choose a fresh snapshot name or a backup wrapper that selects a new name
  on each invocation.

Intervals are boot-local. A scheduled service runs at most one instance of
its job and uses the supervisor's normal timeout and resource cleanup.
`svc status NAME` reports its last exit, and `svc stop NAME` disables its
schedule. `maint status` reports scrub and rotation counts. `maint off`
clears the built-in schedules.

## Support export

`support export` creates `/data/support.json`. With exchange writes enabled,
`support export exchange` creates `/exchange/SUPPORT.JSN` for transfer to
another machine. Both contain versioned numeric device, storage, service and
recent trace summaries. The trace section counts event types. File paths,
process arguments, environment values, keys, and passwords stay outside
the export schema.

Read and validate the file on a host with
`python scripts/read-support-bundle.py SUPPORT.JSN`.
