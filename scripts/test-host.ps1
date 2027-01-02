# Run every native host-test suite with one compiler and report each result.
# Emulator suites (test-*-qemu, test-qemu, test-gdb) and image checks are
# separate because they need a built kernel or disk image.
[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe',[string[]]$Skip=@(),[string]$Image)
. "$PSScriptRoot/windows-tools.ps1"
$suites=@('app-args','app-env','app-profile','arch-fault','block-queue','brcm-auth','btree','byte-pipe','compress','concurrency-model','data-backup','data-v6-extents','data-v6-journal','data-v6-writes','device-inventory',
    'desktop-graphics','dhcp','dns','enterprise','heap','installer','ktest','memory','mmu','netprobe','network-session','p256','package','package-trust','persist-v4','persist-v5','pl011-tx',
    'pi5-health','process-state','ramfs','resources','rp1','sae-h2e','sae-hunt','sae-session',
    'syscall-policy','tasks','terminal','tick','trust-time','usb','user-allocator','user-heap','user-mmu','user-tools','ustar',
    'wifi','wpa-keys','net-protocols','native-media','gpio-bus','sdhci','watchdog-nvme','bt-hci','media-phase70','dwarf','x509-path','regex','sed','shutil','textcols','encode','filesplit','checksums','filetype','charconv','tabulate','numtheory','shuffle','look','bigint','life','markdown','image-pnm','png-write','json-patch','xxd','blake2b','kdf','hmac','shamir','bech32','qprint','uucode','hexrec','sieve','crc-model','x509-info','sudoku','graph','huffman','rgrep','tree-view','sync-plan','pwgen','jfmt','units','numfmt','sortkey','ustats','utags','uloc','utest','umaze','ucdecl')
if ($Image) {
    $Image=(Resolve-Path -LiteralPath $Image).Path
    $suites+=@('elf-app','fdt','files','framebuffer','gic','reboot','storage','tls-live','tls13-stream')
}
# The compiler's own DLLs must be found when the test executables run.
$compilerDirectory=Split-Path -Parent $HostCompiler
if ($compilerDirectory -and (Test-Path -LiteralPath $compilerDirectory)) { $env:PATH="$compilerDirectory;$env:PATH" }
$failed=@()
$timer=[Diagnostics.Stopwatch]::StartNew()
foreach ($suite in $suites) {
    if ($suite -in $Skip) { Write-Output "SKIP: $suite"; continue }
    $started=$timer.Elapsed.TotalSeconds
    # A separate process per suite: some suites leave session state behind
    # that changes how later native test executables receive arguments.
    $ErrorActionPreference='Continue'
    $arguments=@()
    if ($suite -in 'files','framebuffer','storage') { $arguments+=@('-Image',$Image) }
    # Windows Smart App Control can refuse a freshly linked test executable
    # before it runs. That is a host policy result, not a test failure:
    # rebuild and retry up to twice before reporting it.
    for ($attempt=1;$attempt -le 3;++$attempt) {
        $log=& powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot/test-$suite.ps1" -HostCompiler $HostCompiler @arguments 2>&1
        $code=$LASTEXITCODE
        if (!$code -or !(($log | Out-String) -match 'blocked this file')) { break }
        if ($attempt -eq 3) { $log=@($log)+'Blocked three times by Windows Application Control; run this suite again or allow the build directory.' }
    }
    $ErrorActionPreference='Stop'
    if ($code -eq 0) {
        Write-Output ("HOST PASS: {0} ({1:N1}s)" -f $suite,($timer.Elapsed.TotalSeconds-$started))
    } else {
        Write-Output "HOST FAIL: $suite"
        $log | Select-Object -Last 12 | ForEach-Object { Write-Output "    $_" }
        $failed+=$suite
    }
}
Write-Output ("Host suites: {0} run, {1} failed, {2:N0}s" -f ($suites.Count-$Skip.Count),$failed.Count,$timer.Elapsed.TotalSeconds)
if ($failed) { throw "Host suites failed: $($failed -join ', ')" }
