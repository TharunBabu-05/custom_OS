[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/syscall-policy-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/syscall_policy_host.c kernel/syscall/policy.c -o build/syscall-policy-tests/policy.exe
    if ($LASTEXITCODE) { throw 'Syscall policy test compilation failed' }
    & ./build/syscall-policy-tests/policy.exe
    if ($LASTEXITCODE) { throw 'Syscall policy tests failed' }
} finally { Pop-Location }
