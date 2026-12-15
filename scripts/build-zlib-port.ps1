[CmdletBinding()]
param()
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out='build/zlib-port'
    $runtime='build/apps'
    $version='1.4'
    $source="$out/zlib-$version"
    $archive="$source.tar.gz"
    $hash='02DD159783677A749C04ADBDD02B55B8A2BCC7E054F51B76B549199A916AD584'
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    if (!(Test-Path -LiteralPath $archive)) {
        $download="$archive.download"
        try {
            @'
import shutil
import sys
import urllib.request

with urllib.request.urlopen(sys.argv[1], timeout=45) as source, open(sys.argv[2], "wb") as target:
    shutil.copyfileobj(source, target)
'@ | python - "https://zlib.net/fossils/zlib-$version.tar.gz" $download
            if ($LASTEXITCODE) { throw 'zlib download failed' }
            if ((Get-FileHash -LiteralPath $download).Hash -cne $hash) { throw 'zlib archive checksum mismatch' }
            Move-Item -LiteralPath $download -Destination $archive
        } finally {
            if (Test-Path -LiteralPath $download) { Remove-Item -LiteralPath $download }
        }
    }
    if ((Get-FileHash -LiteralPath $archive).Hash -cne $hash) { throw 'zlib archive checksum mismatch' }
    & tar.exe -xf $archive -C $out
    if ($LASTEXITCODE) { throw 'zlib extraction failed' }
    $flags=@('-std=c11','-Os','-fPIC','-ffreestanding','-fno-builtin','-fno-stack-protector',
        '-fno-unwind-tables','-fno-asynchronous-unwind-tables','-ffunction-sections','-fdata-sections',
        '-Iuser/runtime/posix','-Iuser/runtime','-Iinclude',"-I$source",'-DHAVE_UNISTD_H',
        '-Werror=implicit-function-declaration')
    $objects=@(foreach ($name in @('adler32','compress','crc32','deflate','gzclose','gzlib',
        'gzread','gzwrite','infback','inffast','inflate','inftrees','trees','uncompr','zutil','test/example')) {
        $object="$out/$(Split-Path $name -Leaf).o"
        Invoke-Tool gcc ($flags+@('-Dmalloc=ouros_zlib_malloc','-Dcalloc=ouros_zlib_calloc',
            '-Dfree=ouros_zlib_free','-c',"$source/$name.c",'-o',$object))
        $object
    })
    Invoke-Tool gcc ($flags+@('-c','user/runtime/zlib_port.c','-o',"$out/port.o"))
    foreach ($name in @('posix','posix_main')) {
        Invoke-Tool gcc ($flags+@('-c',"user/runtime/$name.c",'-o',"$out/$name.o"))
    }
    Invoke-Tool gcc @('-c','user/runtime/sigreturn.S','-o',"$out/sigreturn.o")
    Invoke-Tool gcc @('-mcpu=cortex-a53','-DOUROS_DYNAMIC_START','-c','user/runtime/start.S','-o',"$out/start.o")
    $linker=(Get-Content -Raw user/runtime/user-pie.ld).Replace('    dynamic PT_DYNAMIC FLAGS(6);',
        "    dynamic PT_DYNAMIC FLAGS(6);`n    interpreter PT_INTERP FLAGS(4);").Replace('    .hash :',
        "    .interp : { *(.interp) } :ro :interpreter`n    .hash :")
    Set-Content -Encoding ASCII -LiteralPath "$out/zlib.ld" -Value $linker
    Invoke-Tool ld (@('-pie','-dynamic-linker','/boot/LD-OUROS.SO','--hash-style=sysv','--build-id=none',
        '-z','now','-z','text','-z','max-page-size=4096','--gc-sections','-T',"$out/zlib.ld",'-o',"$out/ZEXAMPLE.ELF",
        "$out/start.o","$out/port.o","$out/posix.o","$out/posix_main.o","$out/sigreturn.o")+$objects+@("$runtime/LIBC.SO"))
    $report=Invoke-Tool readelf @('-l','-d',"$out/ZEXAMPLE.ELF")
    if (($report -join "`n") -notmatch 'Shared library: \[LIBC.SO\]' -or
        ($report -join "`n") -notmatch 'Requesting program interpreter: /boot/LD-OUROS.SO') {
        throw 'zlib sample was not linked against the OurOS shared runtime'
    }
    Invoke-Tool strip @('--strip-all',"$out/ZEXAMPLE.ELF")
    Invoke-Tool gcc ($flags+@('-c','tests/zlib_persistent.c','-o',"$out/persistent.o"))
    $compressOnly=@('adler32','compress','crc32','deflate','trees','zutil') | ForEach-Object { "$out/$_.o" }
    Invoke-Tool ld (@('-pie','-dynamic-linker','/boot/LD-OUROS.SO','--hash-style=sysv','--build-id=none',
        '-z','now','-z','text','-z','max-page-size=4096','--gc-sections','-T',"$out/zlib.ld",'-o',"$out/ZPERSIST.ELF",
        "$out/start.o","$out/port.o","$out/persistent.o")+$compressOnly+@("$runtime/LIBC.SO"))
    Invoke-Tool strip @('--strip-all',"$out/ZPERSIST.ELF")
    Copy-Item -LiteralPath "$source/LICENSE" -Destination "$out/ZLIBLIC.TXT"
    Write-Output "PASS: built upstream zlib $version and its original example against OurOS LIBC.SO."
} finally { Pop-Location }
