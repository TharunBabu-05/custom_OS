# 0004 Validate static and dynamic ELF before execution

The ELF loader checks program headers, address ranges, entry points and page permissions before mapping an executable. Dynamic ELF adds a bounded dependency and relocation phase. Relocation writes must target validated writable segments. The resulting mappings preserve W^X.

On profiles enforcing signed execution, the loader checks the executable and each loaded dependency against the configured trust policy. Evidence for the static loader, dynamic loader and signed-execution profile is maintained separately because they exercise different paths.
