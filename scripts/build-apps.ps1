# Original freestanding sample executables. Outputs are regular project files.
[CmdletBinding()]
param([string]$OutputDirectory,[string]$Only,[ValidateSet('Gcc','Clang')][string]$Compiler='Gcc',
      [string]$ClangDirectory,[switch]$Symbols)
. "$PSScriptRoot/windows-tools.ps1"
. "$PSScriptRoot/compact-symbols.ps1"
. "$PSScriptRoot/reproducible.ps1"
Push-Location $ProjectRoot
try {
    $out=if ($OutputDirectory) { $OutputDirectory } elseif ($Compiler -eq 'Clang') { 'build/clang/apps' } else { 'build/apps' }
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    $flags=@('-std=c11','-Os','-Wall','-Wextra','-Werror','-Wstrict-prototypes',
        '-ffreestanding','-fno-builtin','-fno-stack-protector','-fno-pic','-fno-pie',
        '-fno-unwind-tables','-fno-asynchronous-unwind-tables','-mgeneral-regs-only',
        '-mstrict-align','-mno-outline-atomics','-mabi=lp64','-mlittle-endian',
        '-fno-tree-loop-distribute-patterns','-ffunction-sections','-fdata-sections',
        '-mcpu=cortex-a53','-Iinclude','-Iuser/runtime','-Iuser/runtime/posix','-fno-omit-frame-pointer','-fno-optimize-sibling-calls') + @(Get-OurOSBuildFlags $ProjectRoot)
    function Write-AppSymbols([string]$Name) {
        if (!$Symbols) { return }
        Write-CompactSymbols "$out/$Name.ELF" "$out/$Name.SYM"
    }
    Invoke-Tool gcc @('-mcpu=cortex-a53','-c','user/runtime/start.S','-o',"$out/start.o")
    # Keep the shared helpers inside the existing v4-compatible shell bound.
    Invoke-Tool gcc ($flags+@('-fno-tree-loop-optimize','-c','lib/memory.c','-o',"$out/memory.o"))
    if (!$Only -or $Only -eq 'libcchk') {
        Invoke-Tool gcc ($flags+@('-DOUROS_MEMORY_NEON','-fno-tree-loop-optimize','-c','lib/memory.c','-o',"$out/memory-neon-dispatch.o"))
        Invoke-Tool gcc @('-mcpu=cortex-a53','-c','user/runtime/memory_neon.S','-o',"$out/memory-neon.o")
    }
    Invoke-Tool gcc ($flags+@('-c','user/runtime/allocator.c','-o',"$out/allocator.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/allocator_svc.c','-o',"$out/allocator-svc.o"))
    # The C library subset formats doubles, so it keeps FP/SIMD enabled.
    $fpFlags=@($flags | Where-Object { $_ -ne '-mgeneral-regs-only' })
    Invoke-Tool gcc ($fpFlags+@('-c','user/runtime/libc.c','-o',"$out/libc.o"))
    foreach ($source in @('scan','time','tz','math','regex','sed_engine','shutil','textcols','encode','filesplit','checksums','filetype','charconv','tabulate','numtheory','shuffle','look','dc_engine','life','markdown','xxd_engine','qprint','uucode','hexrec','sieve','sudoku','graph','huffman','rgrep_engine','tree_view','sync_plan','pwgen','sortkey','ctags','sloc','utest','utest_suites','maze','cdecl')) {
        $runtimeFlags=if ($source -in @('scan','math','shutil')) { $fpFlags } else { $flags }
        Invoke-Tool gcc ($runtimeFlags+@('-c',"user/runtime/$source.c",'-o',"$out/$source.o"))
    }
    Invoke-Tool gcc @('-mcpu=cortex-a53','-c','user/runtime/setjmp.S','-o',"$out/setjmp.o")
    Invoke-Tool gcc ($flags+@('-c','kernel/process/app_args.c','-o',"$out/app_args.o"))
    # Optimize the shell across its parser boundary.
    if (!$Only -or $Only -eq 'shell') {
        Invoke-Tool gcc ($flags+@('-Oz','-fomit-frame-pointer','-flto','-c','kernel/process/app_args.c','-o',"$out/app_args-shell.o"))
    }
    Invoke-Tool gcc ($flags+@('-DOUROS_CRYPTO_ACCEL','-c','lib/sha256.c','-o',"$out/sha256.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/tls_net.c','-o',"$out/tls_net.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/http_net.c','-o',"$out/http_net.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/tcp_io.c','-o',"$out/tcp_io.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/udp_io.c','-o',"$out/udp_io.o"))
    Invoke-Tool gcc ($flags+@('-c','network/ipv6.c','-o',"$out/ipv6.o"))
    Invoke-Tool gcc ($flags+@('-c','network/dns.c','-o',"$out/dns.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/dir_walk.c','-o',"$out/dir_walk.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/audio_client.c','-o',"$out/audio_client.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/gui_client.c','-o',"$out/gui_client.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/wave.c','-o',"$out/wave.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/wave_mix.c','-o',"$out/wave_mix.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/text_io.c','-o',"$out/text_io.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/ustar.c','-o',"$out/ustar.o"))
    Invoke-Tool gcc ($flags+@('-c','kernel/process/elf_app.c','-o',"$out/elf_app.o"))
    Invoke-Tool gcc ($flags+@('-c','lib/crypto_ce.c','-o',"$out/crypto-ce.o"))
    Invoke-Tool gcc @('-c','arch/aarch64/crypto/ce.S','-o',"$out/crypto-ce-asm.o")
    foreach ($source in @('crypto','p256','ecdsa','x25519','rsa_verify','sha384','sigverify','trust_time','pinned_cert','tls13_auth','tls13_keys','aes','aes_gcm','tls13_client','http_download','http1','http2','websocket','ssh2','compress','image_decode','audio_stream','synth','btree','gfx3d','ui','chacha_aead','json','blake2s','wireguard','bigint','image_pnm','png_write','json_patch','blake2b','kdf','hmac','shamir','bech32','crc_model','x509_info','json_format','units','numfmt','ustats')) {
        $accel=if ($source -in @('aes','aes_gcm')) { @('-DOUROS_CRYPTO_ACCEL') } else { @() }
        # Only SSH.ELF links ssh2; size it for one v2 package member, as ssh.c.
        if ($source -eq 'ssh2') { $accel=@('-Oz','-fomit-frame-pointer','-foptimize-sibling-calls') }
        Invoke-Tool gcc ($flags+@($accel)+@('-c',"lib/$source.c",'-o',"$out/$source.o"))
    }
    foreach ($source in @('native_dev','native_object','dwarf','attest_doc','unified_diff','ucc_preprocess','ucc_digit','ucc_number','pledge')) {
        Invoke-Tool gcc ($flags+@('-c',"user/runtime/$source.c",'-o',"$out/$source.o"))
    }
    $runtimeObjects=@('memory','allocator','allocator-svc','libc','scan','time','tz','math','regex','sed_engine','shutil','textcols','encode','filesplit','checksums','filetype','charconv','tabulate','numtheory','shuffle','look','dc_engine','life','markdown','xxd_engine','qprint','uucode','hexrec','sieve','sudoku','graph','huffman','rgrep_engine','tree_view','sync_plan','pwgen','sortkey','ctags','sloc','utest','utest_suites','maze','cdecl','setjmp','app_args','sha256','crypto-ce','crypto-ce-asm','tls_net',
        'tcp_io','udp_io','ipv6','dns','dir_walk','wave','wave_mix','text_io','ustar','elf_app','audio_client','gui_client',
        'crypto','p256','ecdsa','x25519','rsa_verify','sha384','sigverify','trust_time','pinned_cert','tls13_auth','tls13_keys','aes','aes_gcm',
        'tls13_client','http_download','http_net','http1','http2','websocket','ssh2','compress','image_decode','audio_stream','synth','btree','gfx3d','ui','chacha_aead','json','blake2s','wireguard','bigint','image_pnm','png_write','json_patch','blake2b','kdf','hmac','shamir','bech32','crc_model','x509_info','json_format','units','numfmt','ustats','native_dev','native_object','dwarf','attest_doc','unified_diff','ucc_preprocess','ucc_digit','ucc_number','pledge')
    $archive="$out/libuos.a"
    $temporaryArchive="$out/libuos-$([guid]::NewGuid().ToString('N')).a"
    try {
        Invoke-Tool ar (@('rcsD',$temporaryArchive)+@($runtimeObjects | ForEach-Object { "$out/$_.o" }))
        Move-Item -LiteralPath $temporaryArchive -Destination $archive -Force
    } finally {
        if (Test-Path -LiteralPath $temporaryArchive) { Remove-Item -LiteralPath $temporaryArchive }
    }
    if (!$Only -or $Only -in 'dynchk','piechk') {
        $pic=@($flags+@('-fPIC'))
        $picFp=@($fpFlags+@('-fPIC'))
        Invoke-Tool gcc ($picFp+@('-c','user/runtime/libc.c','-o',"$out/libc-pic.o"))
        Invoke-Tool gcc ($pic+@('-c','user/runtime/allocator.c','-o',"$out/allocator-pic.o"))
        Invoke-Tool gcc ($pic+@('-c','user/runtime/allocator_svc.c','-o',"$out/allocator-svc-pic.o"))
        Invoke-Tool gcc ($pic+@('-fno-tree-loop-optimize','-c','lib/memory.c','-o',"$out/memory-pic.o"))
    }
    if (!$Only -or $Only -eq 'dynchk') {
        foreach ($source in @('scan','time','tz','math','regex')) {
            $runtimeFlags=if ($source -in @('scan','math')) { $picFp } else { $pic }
            Invoke-Tool gcc ($runtimeFlags+@('-c',"user/runtime/$source.c",'-o',"$out/$source-pic.o"))
        }
        $shared=@('-shared','--hash-style=sysv','--build-id=none','--no-undefined','-z','now','-z','max-page-size=4096',
            '-T','user/runtime/user-pie.ld')
        Invoke-Tool gcc @('-mcpu=cortex-a53','-c','user/runtime/sdk-note.S','-o',"$out/sdk-note.o")
        Invoke-Tool ld ($shared+@('-Bsymbolic','-soname','LIBC.SO','-e','0','-o',"$out/LIBC.SO",
            "$out/sdk-note.o","$out/libc-pic.o","$out/allocator-pic.o","$out/allocator-svc-pic.o","$out/memory-pic.o",
            "$out/scan-pic.o","$out/time-pic.o","$out/tz-pic.o","$out/math-pic.o","$out/regex-pic.o","$out/setjmp.o"))
        Invoke-Tool gcc @('-mcpu=cortex-a53','-c','user/runtime/ld-ouros.S','-o',"$out/ld-ouros.o")
        Invoke-Tool ld ($shared+@('-o',"$out/LD-OUROS.SO","$out/ld-ouros.o"))
    }
    if (!$Only -or $Only -in 'posixchk','sigchk','pthchk','cgctl','shmchk','jobchk') {
        Invoke-Tool gcc ($flags+@('-c','user/runtime/posix.c','-o',"$out/posix.o"))
        Invoke-Tool gcc ($flags+@('-c','user/runtime/posix_main.c','-o',"$out/posix_main.o"))
        Invoke-Tool gcc ($flags+@('-c','user/runtime/pthread.c','-o',"$out/pthread.o"))
        Invoke-Tool gcc ($flags+@('-c','user/runtime/inet.c','-o',"$out/inet.o"))
        Invoke-Tool gcc ($flags+@('-c','user/runtime/dlfcn.c','-o',"$out/dlfcn.o"))
        Invoke-Tool gcc @('-mcpu=cortex-a53','-c','user/runtime/sigreturn.S','-o',"$out/sigreturn.o")
        Invoke-Tool ar @('rcsD',"$out/libposix.a","$out/posix.o","$out/posix_main.o","$out/sigreturn.o","$out/pthread.o","$out/inet.o","$out/dlfcn.o")
    }
    $imageLimit=16777216
    $built=0
    $fpApps=@('fpchk','forkchk','libcchk','thrchk','uwasm')
    # Segmented RX/RO/RW applications with writable globals.
    $segmentedApps=@('edit','elfchk','forkchk','libcchk','thrchk','uasm','ucc','umake','ugit','diff','patch','ukv','pkgbuild','perf','ourvm','uld','uar','udbg','uwasm','utun','uraft','uhttpd','ubrowse','ujq','uchat','ulua','ufm','guicomp','uterm','software')
    foreach ($app in @('hello','counter','fault','badptr','files','leak','spin','busy','kern','text','xstack','echo','pwd','cat','ls','sleep','sleeper','dozer','toolchk','shell','ttychk','ttydeny','mutate','copychk','spawnchk','childchk','orphan','capchk','ttypar','iochk','ioraw','stream','hash','pipechk','datacap','datagen','mvchk','dirchk','replchk','exec','execchk','env','envchk','envrace','profchk','memchk','memdemo','heapchk','heapdemo','ps','v4chk','bigapp','df','udpchk','tcpchk','utccheck','certchk','tlschk','tlsecho','pkgget','grep','wc','head','find','du','cmp','hexdump','wavinfo','wavtone','wavedit','tail','cut','sort','uniq','tr','tar','fdchk','fddup','fdnum','corechk','pkg32','treechk','schedchk','mapcat','vmchk','mmapchk','oomchk','wordchk','thrchk','localchk','largechk','piechk','dynchk','posixchk','pagechk','ports','ipcecho','chanchk','eventchk','limchk','sysstat','procevt','tmrchk','netstat','elfchk','stackchk','fpchk','forkchk','libcchk','tcpsrv','tty','more','edit','compress','fschk','top','login','httpget','forth','svcfuzz','rtchk','fw','doh','webstat','ssh','imgview','software','audiod','ptychk','contain','nschk','govchk','uasm','ucc','umake','ugit','diff','patch','ukv','pkgbuild','perf','ourvm','cube3d','guicomp','uterm','clipd','uld','uar','udbg','uwasm','utun','uraft','uhttpd','ubrowse','ujq','uchat','ulua','ufm','usynth','ufuse','ubackup','auditd','secchk','umux','ucrash','ustrace','upcap','osctl','portdiag','init','uprof','date','faultchk','sigchk','pthchk','cgctl','sandbox','escchk','shmchk','jobchk','secatk','ckcount','cimage','cbox','sysfuzz','dbgdemo','attest','sed','xargs','tee','seq','printf','yes','paste','join','comm','fold','nl','expand','rev','tac','base64','base32','od','shasum','split','csplit','cksum','sum','file','strings','iconv','column','tsort','factor','shuf','look','dc','ulife','umd','uimg','xxd','b2sum','ukdf','uhmac','ushamir','bech32','qprint','uuencode','uudecode','uihex','primes','crcsum','ucert','usudoku','ugraph','uhuff','rgrep','tree','usync','upwgen','jfmt','units','numfmt','ustats','utags','uloc','utest','umaze','ucdecl')) {
        if ($Only -and $app -ne $Only) { continue }
        $name=$app.ToUpperInvariant()
        $appFlags=if ($app -eq 'shell') { $flags+@('-Oz','-fomit-frame-pointer','-flto') } else { $flags }
        # DBGDEMO.ELF keeps unoptimized code and its DWARF for udbg (task 605).
        if ($app -eq 'dbgdemo') { $appFlags=@($flags | Where-Object { $_ -ne '-Os' })+@('-O0','-g') }
        # SSH.ELF must fit one v2 package member (49,152 bytes, package_format.h).
        if ($app -eq 'ssh') { $appFlags=$flags+@('-Oz','-fomit-frame-pointer','-foptimize-sibling-calls') }
        if ($app -eq 'ustrace') {
            $abi=Get-Content -Raw -LiteralPath include/user_abi.h
            $scope=[regex]::Match($abi,'(?s)enum uos_syscall\s*\{([^}]*)\}').Groups[1].Value
            $names=[regex]::Matches($scope,'\bUOS_SYS_(\w+)\s*=\s*(\d+)')
            @('static const char *const syscall_names[UOS_SYS_LAST+1]={';
                foreach ($entry in $names) {
                    '    ['+$entry.Groups[2].Value+']="'+$entry.Groups[1].Value.ToLowerInvariant()+'",'
                }; '};') | Set-Content -Encoding ASCII -LiteralPath "$out/syscall-names.h"
            $appFlags+=@("-I$out")
        }
        if ($Compiler -eq 'Gcc') { $appFlags+=@("-frandom-seed=user/applications/$app.c") }
        # FP/SIMD applications: the kernel saves V0-V31, FPSR and FPCR per process.
        if ($app -in $fpApps) { $appFlags=@($appFlags | Where-Object { $_ -ne '-mgeneral-regs-only' }) }
        if ($app -eq 'dynchk') {
            Invoke-Tool gcc @('-mcpu=cortex-a53','-DOUROS_DYNAMIC_START','-c','user/runtime/start.S','-o',"$out/start-dynamic.o")
            $template=Get-Content -Raw -LiteralPath 'user/runtime/user-pie.ld'
            $dynamicLinker="$out/user-dynamic.ld"
            $template=$template.Replace('    dynamic PT_DYNAMIC FLAGS(6);',"    dynamic PT_DYNAMIC FLAGS(6);`n    interpreter PT_INTERP FLAGS(4);")
            $template=$template.Replace('    .hash :',"    .interp : { *(.interp) } :ro :interpreter`n    .hash :")
            Set-Content -Encoding ASCII -LiteralPath $dynamicLinker -Value $template
            Invoke-Tool gcc ($appFlags+@('-fPIC','-c',"user/applications/$app.c",'-o',"$out/$app.o"))
            Invoke-Tool ld @('-pie','-dynamic-linker','/boot/LD-OUROS.SO','--hash-style=sysv','--build-id=none','-z','now',
                '-z','max-page-size=4096','--gc-sections','-T',$dynamicLinker,'-o',"$out/$name.ELF",
                "$out/start-dynamic.o","$out/$app.o","$out/LIBC.SO")
            $headers=Invoke-Tool readelf @('-h','-l','-d','-r',"$out/$name.ELF")
            $headers | Set-Content -Encoding ASCII "$out/$name.readelf.txt"
            $report=$headers -join "`n"
            if ($report -notmatch 'Requesting program interpreter: /boot/LD-OUROS.SO' -or
                $report -notmatch 'Shared library: \[LIBC.SO\]' -or $report -notmatch 'R_AARCH64_JUMP_SL' -or
                $report -notmatch 'R_AARCH64_GLOB_DA') { throw 'Dynamic ELF validation failed' }
            Write-AppSymbols $name
            Invoke-Tool strip @('--strip-all',"$out/$name.ELF","$out/LIBC.SO","$out/LD-OUROS.SO")
            Write-Output "PASS: $name.ELF uses the OurOS interpreter and shared libc."
            ++$built
            continue
        }
        if ($app -eq 'piechk') {
            Invoke-Tool gcc ($appFlags+@('-fPIE','-c',"user/applications/$app.c",'-o',"$out/$app.o"))
            Invoke-Tool gcc ($pic+@('-c','kernel/process/app_args.c','-o',"$out/app_args-pic.o"))
            Invoke-Tool ld @('-pie','--no-dynamic-linker','--hash-style=sysv','--build-id=none','-z','now','-z','max-page-size=4096',
                '--gc-sections','-T','user/runtime/user-pie.ld','-o',"$out/$name.ELF","$out/start.o","$out/$app.o",
                "$out/libc-pic.o","$out/allocator-pic.o","$out/allocator-svc-pic.o","$out/memory-pic.o","$out/app_args-pic.o")
            $headers=Invoke-Tool readelf @('-h','-l','-d','-r',"$out/$name.ELF")
            $headers | Set-Content -Encoding ASCII "$out/$name.readelf.txt"
            if (($headers -join "\`n") -notmatch 'Type:\s+DYN' -or ($headers -join "\`n") -notmatch 'R_AARCH64_RELATIV') {
                throw "$name did not produce an AArch64 relative relocation"
            }
            Write-AppSymbols $name
            Invoke-Tool strip @('--strip-all',"$out/$name.ELF")
            Write-Output "PASS: $name.ELF position-independent executable."
            ++$built
            continue
        }
        Invoke-Tool gcc ($appFlags+@('-c',"user/applications/$app.c",'-o',"$out/$app.o"))
        $extra=@()
        if ($app -in 'posixchk','sigchk','pthchk','cgctl','shmchk','jobchk') { $extra+=@("$out/libposix.a") }
        if ($app -eq 'shell') { $extra+=@("$out/app_args-shell.o") }
        if ($app -eq 'libcchk') { $extra+=@("$out/memory-neon-dispatch.o","$out/memory-neon.o") }
        if ($app -eq 'uwasm') {
            Invoke-Tool gcc ($appFlags+@('-c','user/runtime/wasm_numeric.c','-o',"$out/wasm-numeric.o"))
            Invoke-Tool gcc ($appFlags+@('-c','user/runtime/wasi_host.c','-o',"$out/wasi-host.o"))
            $extra+=@("$out/wasm-numeric.o","$out/wasi-host.o")
        }
        $segmented=$app -in $segmentedApps
        $linker=if ($segmented) { 'user/runtime/user-segmented.ld' } else { 'user/runtime/user.ld' }
        $base=0x2000000000L
        $compactShell=$false
        for ($attempt=0; $attempt -lt 3; ++$attempt) {
            $define="--defsym=__app_base=$base"
            if ($app -eq 'shell') {
                Invoke-Tool gcc (@('-flto','-frandom-seed=user/applications/shell.c','-Oz','-fomit-frame-pointer','-nostdlib','-fno-pie','-Wl,--build-id=none','-Wl,--no-undefined','-Wl,--gc-sections',
                    '-Wl,-z,max-page-size=4096',"-Wl,$define",'-T',$linker,
                    "-Wl,-Map=$out/$name.map",'-o',"$out/$name.ELF","$out/start.o","$out/$app.o")+$extra+@($archive))
            } else {
                Invoke-Tool ld (@('--build-id=none','--no-undefined','--gc-sections','-z','max-page-size=4096',
                    $define,'-T',$linker,"-Map=$out/$name.map",'-o',"$out/$name.ELF","$out/start.o","$out/$app.o")+$extra+@($archive))
            }
            $bytes=[IO.File]::ReadAllBytes((Join-Path $ProjectRoot "$out/$name.ELF"))
            $programAt=[int][BitConverter]::ToUInt64($bytes,32)
            $programs=[BitConverter]::ToUInt16($bytes,56)
            $fileEnd=$programAt+56*$programs
            $imageEnd=$base
            $writable=$false
            for ($i=0; $i -lt $programs; ++$i) {
                $at=$programAt+56*$i
                if ([BitConverter]::ToUInt32($bytes,$at) -ne 1) { continue }
                $stored=[BitConverter]::ToUInt64($bytes,$at+32)
                $memory=[BitConverter]::ToUInt64($bytes,$at+40)
                if ($stored) { $fileEnd=[Math]::Max($fileEnd,[long]([BitConverter]::ToUInt64($bytes,$at+8)+$stored)) }
                if ($memory) { $imageEnd=[Math]::Max($imageEnd,[long]([BitConverter]::ToUInt64($bytes,$at+16)+$memory)) }
                $writable=$writable -or ($memory -and [BitConverter]::ToUInt32($bytes,$at+4) -eq 6)
            }
            if ($app -eq 'shell' -and !$compactShell -and !$writable -and $fileEnd -gt 16384) {
                # The installed shell still fits a v4 file when it has no writable segments.
                $source=Get-Content -Raw -LiteralPath $linker
                $linker="$out/shell-compact.ld"
                ($source -replace '(?m)^\s+writable PT_LOAD FLAGS\(6\);\r?\n','' -replace ':writable',':image') |
                    Set-Content -Encoding ASCII -LiteralPath $linker
                $compactShell=$true
            } elseif ($base -eq 0x2000000000L -and $imageEnd-$base -gt 65536) {
                $base=0x2070000000L
            } else { break }
        }
        $undefined=Invoke-Tool nm @('-u',"$out/$name.ELF")
        Write-AppSymbols $name
        if ($app -ne 'dbgdemo') { Invoke-Tool strip @('--strip-all',"$out/$name.ELF") }
        # The shell and SSH drop the section header table, which loading never
        # reads, so each fits its package member limit (SSH.ELF: 49,152 bytes).
        if ($app -in @('shell','ssh')) {
            Invoke-Tool objdump @('-d',"$out/$name.ELF") | Set-Content -Encoding ASCII "$out/$name.disassembly.txt"
            $compactSource=[IO.File]::ReadAllBytes((Join-Path $ProjectRoot "$out/$name.ELF"))
            if ($fileEnd -gt $compactSource.Length) { throw 'Invalid shell LOAD extent' }
            foreach ($index in (40..47)+(58..63)) { $compactSource[$index]=0 }
            [byte[]]$compact=New-Object byte[] $fileEnd
            [Array]::Copy($compactSource,$compact,$fileEnd)
            [IO.File]::WriteAllBytes((Join-Path $ProjectRoot "$out/$name.ELF"),$compact)
        }
        $headers=Invoke-Tool readelf @('-h','-l','-d',"$out/$name.ELF")
        $headers | Set-Content -Encoding ASCII "$out/$name.readelf.txt"
        $text=$headers -join "`n"
        if ($text -notmatch 'Class:\s+ELF64' -or $text -notmatch 'Machine:\s+AArch64' -or
            $text -notmatch 'Type:\s+EXEC' -or $text -notmatch 'Data:.*little endian' -or
            $text -cmatch 'INTERP|NEEDED|DYNAMIC' -or $undefined) { throw "Invalid user ELF: $name" }
        $bytes=[IO.File]::ReadAllBytes((Join-Path $ProjectRoot "$out/$name.ELF"))
        if (!$bytes.Length -or $bytes.Length -gt $imageLimit) { throw "$name exceeds its configured executable bound" }
        $phoff=[BitConverter]::ToUInt64($bytes,32)
        $phnum=[BitConverter]::ToUInt16($bytes,56)
        if ($phnum -lt 1 -or $phnum -gt 3 -or $phoff -lt 64 -or $phoff -gt $bytes.Length-56*$phnum) {
            throw "$name unexpected program header table"
        }
        $priorEnd=$base
        $activeFlags=@()
        for ($i=0; $i -lt $phnum; ++$i) {
            $at=[int]$phoff+56*$i
            $offset=[BitConverter]::ToUInt64($bytes,$at+8)
            $address=[BitConverter]::ToUInt64($bytes,$at+16)
            $stored=[BitConverter]::ToUInt64($bytes,$at+32)
            $memory=[BitConverter]::ToUInt64($bytes,$at+40)
            $mode=[BitConverter]::ToUInt32($bytes,$at+4)
            if ([BitConverter]::ToUInt32($bytes,$at) -ne 1 -or $mode -notin 4,5,6) { throw "$name invalid LOAD header" }
            if (!$stored -and !$memory) { continue }
            if ((!$activeFlags.Count -and ($offset -ne 0 -or $address -ne $base -or $mode -ne 5)) -or
                ($stored -and $offset % 4096) -or ($address % 4096) -or $address -lt $priorEnd -or
                $address -ge $base+$imageLimit -or $memory -gt $base+$imageLimit-$address -or
                $stored -gt $memory -or $offset -gt $bytes.Length -or $stored -gt $bytes.Length-$offset) {
                throw "$name unexpected LOAD geometry"
            }
            if ($app -eq 'elfchk' -and $mode -eq 6 -and ($memory-$stored -lt 4096 -or $stored -le 32768)) {
                throw 'ELFCHK must exercise multi-page BSS and initialized data beyond 32 KiB'
            }
            $activeFlags+=$mode
            $priorEnd=$address+$memory
        }
        if (!$activeFlags.Count) { throw "$name has no loadable image" }
        if ($app -notin @('shell','ssh')) { Invoke-Tool objdump @('-d',"$out/$name.ELF") | Set-Content -Encoding ASCII "$out/$name.disassembly.txt" }
        $layout=(@($activeFlags | ForEach-Object { if ($_ -eq 5) { 'RX' } elseif ($_ -eq 4) { 'RO' } else { 'RW' } }) -join '/')
        Write-Output "PASS: $name.ELF AArch64 freestanding $layout user executable, $($bytes.Length) bytes."
        ++$built
    }
    if (!$built) { throw "Unknown application: $Only" }
} finally { Pop-Location }
