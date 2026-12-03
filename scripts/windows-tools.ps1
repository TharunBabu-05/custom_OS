$ErrorActionPreference = 'Stop'
$ProjectRoot = Split-Path $PSScriptRoot -Parent
$ToolBin = Join-Path $ProjectRoot '.dist/arm-gnu-toolchain-13.3.rel1-mingw-w64-i686-aarch64-none-elf/bin'
$QemuExe = Join-Path $ProjectRoot '.dist/qemu/qemu-system-aarch64.exe'
function Invoke-Tool([string]$Name, [string[]]$Arguments) {
    if ($Compiler -eq 'Clang' -and $Name -in 'gcc','ld') {
        $llvmName=if ($Name -eq 'gcc') { 'clang' } else { 'ld.lld' }
        $executable=if ($ClangDirectory) {
            Join-Path $ClangDirectory "$llvmName.exe"
        } else { (Get-Command $llvmName -ErrorAction Stop).Source }
        if ($Name -eq 'gcc') {
            $sysroot=Join-Path (Split-Path $ToolBin -Parent) 'aarch64-none-elf'
            $options=@('--target=aarch64-none-elf',"--sysroot=$sysroot",'-isystem',(Join-Path $sysroot 'include'))
            if ('-nostdlib' -in $Arguments) {
                $options+=@('-fuse-ld=lld','-Wl,-m,aarch64elf')
                if ($ClangDirectory) { $options+="-B$ClangDirectory" }
            }
            $assembly=@($Arguments | Where-Object { $_ -cmatch '\.S$' }).Count -gt 0
            $Arguments=$options+@($Arguments | Where-Object {
                $_ -notmatch '^-fno-tree-|^-mabi=lp64$|^-fno-align-(jumps|loops|labels)$' -and
                (!$assembly -or $_ -ne '-mgeneral-regs-only')
            })
        } else { $Arguments=@('-m','aarch64elf')+$Arguments }
        & $executable @Arguments
        if ($LASTEXITCODE) { throw "$llvmName failed with exit code $LASTEXITCODE" }
        return
    }
    $executable = Join-Path $ToolBin "aarch64-none-elf-$Name.exe"
    if (!(Test-Path -LiteralPath $executable)) { throw 'Run scripts/setup-windows.ps1 first.' }
    & $executable @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Name failed with exit code $LASTEXITCODE" }
}
