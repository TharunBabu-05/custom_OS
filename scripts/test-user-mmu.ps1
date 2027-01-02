[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/user-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/user_mmu_host.c arch/aarch64/mmu/user_mmu.c -o build/user-tests/test-user-mmu.exe
    if ($LASTEXITCODE -ne 0) { throw 'User MMU host compilation failed' }
    & ./build/user-tests/test-user-mmu.exe
    if ($LASTEXITCODE -ne 0) { throw 'User MMU tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/user_vm_host.c kernel/process/user_vm.c kernel/memory/mmu_tables.c lib/sha256.c lib/crypto.c -o build/user-tests/test-user-vm.exe
    if ($LASTEXITCODE -ne 0) { throw 'User VM test compilation failed' }
    & ./build/user-tests/test-user-vm.exe
    if ($LASTEXITCODE -ne 0) { throw 'User VM host tests failed' }
    foreach ($arch in @('aarch64', 'riscv64', 'x86_64', 'stub')) {
        $sources = @('tests/arch_pte_host.c')
        if ($arch -eq 'aarch64') { $sources += 'kernel/memory/mmu_tables.c' }
        else { $sources += "-DOUROS_ARCH_$($arch.ToUpperInvariant())" }
        $exe = "build/user-tests/test-pte-$arch.exe"
        & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude @sources -o $exe
        if ($LASTEXITCODE -ne 0) { throw "$arch descriptor test compilation failed" }
        & (Resolve-Path -LiteralPath $exe).Path
        if ($LASTEXITCODE -ne 0) { throw "$arch descriptor tests failed" }
    }
} finally { Pop-Location }
