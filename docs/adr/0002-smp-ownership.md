# 0002 Keep cross-CPU work and device ownership explicit

Worker CPUs use the SMP queue and task handoff state. Shared data must be published before the worker is signalled. The boot-CPU broker retains operations that depend on device or service state owned by the boot CPU. Verify cleanup after a worker stops, rejoins or loses a resource.

On x86-64 treat scheduling, page-table and filesystem state as distinct lock domains. Validate and copy through the VM lock, then release it before requesting a remote invalidation. Follow the acquisition order of the existing caller when extending a path. Never wait for device I/O while holding a lock the completion path needs.
