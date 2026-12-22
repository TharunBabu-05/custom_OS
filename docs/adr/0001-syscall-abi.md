# 0001 Preserve the syscall ABI

The frozen v1 table defines syscall numbers and errno values that shipped applications use. The v1.1 table records compatible additions, including the distinct stopped-process errno. Keep both historical tables under review and run `python scripts/syscall-abi.py` after changing the public header.

Allocate new numbers at the end of the enum. Applications probe the target ABI and capabilities before using newer operations. Unsupported operations must return the documented error. A change that alters an existing number or contract requires a new ABI generation and an explicit compatibility decision.
