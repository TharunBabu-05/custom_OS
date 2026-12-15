[CmdletBinding()]
param([switch]$Exchange)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"

function Confirm-Tool([string]$Path, [string]$Package) {
    if (!$Path -or !(Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Required executable missing at '$Path' (package: $Package)."
    }
    & $Path --version | Out-Null
    if ($LASTEXITCODE) { throw "Could not run '$Path' (package: $Package)." }
}

if ($PSVersionTable.PSVersion -lt [version]'5.1') {
    throw 'Windows PowerShell 5.1 or newer is required.'
}
$python=(Get-Command python -ErrorAction Stop).Source
& $python -c 'from hashlib import file_digest; import sys, tempfile, zipfile; sys.exit(sys.version_info < (3, 11))'
if ($LASTEXITCODE) { throw 'Python 3.11 or newer with the standard library is required.' }
if ($Exchange) {
    & $python -c 'import pyfatfs.PyFatFS; import pkg_resources'
    if ($LASTEXITCODE) { throw 'Exchange checks require pyfatfs==1.1.0 and setuptools==80.9.0.' }
}
$hostCc=$env:OUROS_HOST_CC
if (!$hostCc) { $hostCc=Join-Path $ProjectRoot '.dist/host-gcc15/mingw64/bin/gcc.exe' }
$clang=$env:OUROS_CLANG
if (!$clang) { $clang=Join-Path $ProjectRoot '.dist/msys-clang/clang64/bin/clang.exe' }
$llvm=Split-Path -Parent $clang
Confirm-Tool $hostCc 'mingw-w64-x86_64-gcc'
Confirm-Tool $clang 'mingw-w64-clang-x86_64-clang'
Confirm-Tool (Join-Path $llvm 'ld.lld.exe') 'mingw-w64-clang-x86_64-lld'
# lld-link uses /? instead of --version. ld.lld above verifies the installation runs.
$link=Join-Path $llvm 'lld-link.exe'
if (!(Test-Path -LiteralPath $link -PathType Leaf)) {
    throw "Required executable missing at '$link' (package: mingw-w64-clang-x86_64-lld)."
}
foreach ($tool in 'llvm-ar','llvm-nm','llvm-objcopy') {
    Confirm-Tool (Join-Path $llvm "$tool.exe") 'mingw-w64-clang-x86_64-llvm-tools'
}
Confirm-Tool (Join-Path $ToolBin 'aarch64-none-elf-gcc.exe') 'GNU Arm Embedded toolchain'
foreach ($target in 'aarch64','riscv64','x86_64') {
    Confirm-Tool (Join-Path (Split-Path -Parent $QemuExe) "qemu-system-$target.exe") 'QEMU Windows'
}
Write-Output 'PASS: Windows runner tools and Python dependencies.'
