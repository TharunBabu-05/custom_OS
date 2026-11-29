# Original freestanding sample executables. Outputs are regular project files.
[CmdletBinding()]
param([string]$OutputDirectory='build/apps',[string]$Only)
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out=$OutputDirectory
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    $flags=@('-std=c11','-Os','-Wall','-Wextra','-Werror','-Wstrict-prototypes',
        '-ffreestanding','-fno-builtin','-fno-stack-protector','-fno-pic','-fno-pie',
        '-fno-unwind-tables','-fno-asynchronous-unwind-tables','-mgeneral-regs-only',
        '-mstrict-align','-mno-outline-atomics','-mabi=lp64','-mlittle-endian',
        '-fno-tree-loop-distribute-patterns','-ffunction-sections','-fdata-sections',
        '-mcpu=cortex-a53','-Iinclude','-Iuser/runtime')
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
    Invoke-Tool gcc ($flags+@('-c','kernel/process/app_args.c','-o',"$out/app_args.o"))
    # Optimize the shell across its parser boundary.
    if (!$Only -or $Only -eq 'shell') {
        Invoke-Tool gcc ($flags+@('-Oz','-fomit-frame-pointer','-flto','-c','kernel/process/app_args.c','-o',"$out/app_args-shell.o"))
    }
    Invoke-Tool gcc ($flags+@('-c','lib/sha256.c','-o',"$out/sha256.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/tls_net.c','-o',"$out/tls_net.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/tcp_io.c','-o',"$out/tcp_io.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/udp_io.c','-o',"$out/udp_io.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/dir_walk.c','-o',"$out/dir_walk.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/wave.c','-o',"$out/wave.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/text_io.c','-o',"$out/text_io.o"))
    Invoke-Tool gcc ($flags+@('-c','user/runtime/ustar.c','-o',"$out/ustar.o"))
    Invoke-Tool gcc ($flags+@('-c','kernel/process/elf_app.c','-o',"$out/elf_app.o"))
    foreach ($source in @('crypto','p256','ecdsa','trust_time','pinned_cert','tls13_auth','tls13_keys','aes','aes_gcm','tls13_client','http_download')) {
        Invoke-Tool gcc ($flags+@('-c',"lib/$source.c",'-o',"$out/$source.o"))
    }
    $built=0
    $fpApps=@('fpchk','libcchk')
    # Segmented RX/RO/RW applications with writable globals.
    $segmentedApps=@('elfchk','libcchk')
    foreach ($app in @('hello','counter','fault','badptr','files','leak','spin','busy','kern','text','xstack','echo','pwd','cat','ls','sleep','sleeper','dozer','toolchk','shell','ttychk','ttydeny','mutate','copychk','spawnchk','childchk','orphan','capchk','ttypar','iochk','ioraw','stream','hash','pipechk','datacap','datagen','mvchk','dirchk','replchk','exec','execchk','env','envchk','envrace','profchk','memchk','memdemo','heapchk','heapdemo','ps','v4chk','bigapp','df','udpchk','tcpchk','utccheck','certchk','tlschk','tlsecho','pkgget','grep','wc','head','find','du','cmp','hexdump','wavinfo','wavtone','wavedit','tail','cut','sort','uniq','tr','tar','fdchk','fddup','corechk','pkg32','treechk','schedchk','mapcat','vmchk','pagechk','ports','ipcecho','chanchk','eventchk','limchk','sysstat','procevt','tmrchk','netstat','elfchk','stackchk','fpchk','libcchk','tcpsrv','tty','more','edit')) {
        if ($Only -and $app -ne $Only) { continue }
        $name=$app.ToUpperInvariant()
        $appFlags=if ($app -eq 'shell') { $flags+@('-Oz','-fomit-frame-pointer','-flto') } else { $flags }
        # FP/SIMD applications: the kernel saves V0-V31, FPSR and FPCR per process.
        if ($app -in $fpApps) { $appFlags=@($appFlags | Where-Object { $_ -ne '-mgeneral-regs-only' }) }
        Invoke-Tool gcc ($appFlags+@('-c',"user/applications/$app.c",'-o',"$out/$app.o"))
        $extra=if ($app -eq 'shell') { @("$out/app_args-shell.o") } else { @() }
        if ($app -in @('hash','tcpchk')) { $extra+=@("$out/sha256.o") }
        if ($app -in @('tcpchk','tlsecho','pkgget','tcpsrv')) { $extra+=@("$out/tcp_io.o") }
        if ($app -eq 'udpchk') { $extra+=@("$out/udp_io.o") }
        if ($app -in @('certchk','tlschk','tlsecho','pkgget')) {
            $extra+=@('sha256','crypto','p256','ecdsa','trust_time','pinned_cert' | ForEach-Object { "$out/$_.o" })
        }
        if ($app -in @('tlschk','tlsecho','pkgget')) { $extra+=@("$out/tls13_auth.o","$out/tls13_keys.o") }
        if ($app -in @('tlsecho','pkgget')) { $extra+=@("$out/tls_net.o","$out/tls13_client.o","$out/aes.o","$out/aes_gcm.o") }
        if ($app -eq 'pkgget') { $extra+=@("$out/http_download.o","$out/elf_app.o") }
        if ($app -in @('wavinfo','wavtone','wavedit')) { $extra+=@("$out/wave.o") }
        if ($app -in @('tail','cut','sort','uniq','tr','sysstat','procevt','tmrchk','netstat','tty','more','edit')) { $extra+=@("$out/text_io.o") }
        if ($app -eq 'tar') { $extra+=@("$out/ustar.o","$out/text_io.o","$out/dir_walk.o") }
        if ($app -in @('find','du')) { $extra+=@("$out/dir_walk.o") }
        if ($app -in @('heapchk','heapdemo')) { $extra+=@("$out/allocator.o","$out/allocator-svc.o") }
        $memoryObject="$out/memory.o"
        if ($app -eq 'libcchk') {
            $memoryObject="$out/memory-neon-dispatch.o"
            $extra+=@("$out/memory-neon.o","$out/libc.o","$out/allocator.o","$out/allocator-svc.o")
        }
        $segmented=$app -in $segmentedApps
        $linker=if ($segmented) { 'user/runtime/user-segmented.ld' } else { 'user/runtime/user.ld' }
        $limit=if ($app -in @('tlsecho','pkgget')) { 32768 } elseif ($app -in @('shell','heapchk','bigapp','certchk','tlschk','elfchk')) { 16384 } elseif ($app -eq 'libcchk') { 32768 } elseif ($app -in @('envchk','memchk','heapdemo','ps','v4chk','udpchk','tcpchk','tar','corechk','vmchk','chanchk','eventchk','limchk','tmrchk','tcpsrv')) { 8192 } else { 4096 }
        if ($app -eq 'shell') {
            Invoke-Tool gcc (@('-flto','-Oz','-fomit-frame-pointer','-nostdlib','-fno-pie','-Wl,--build-id=none','-Wl,--no-undefined','-Wl,--gc-sections',
                '-Wl,-z,max-page-size=4096',"-Wl,--defsym=__app_max_bytes=$limit",'-T','user/runtime/user.ld',
                "-Wl,-Map=$out/$name.map",'-o',"$out/$name.ELF","$out/start.o","$out/$app.o","$out/memory.o")+$extra)
        } else { Invoke-Tool ld (@('--build-id=none','--no-undefined','--gc-sections','-z','max-page-size=4096',
            "--defsym=__app_max_bytes=$limit",
                '-T',$linker,"-Map=$out/$name.map",'-o',"$out/$name.ELF","$out/start.o","$out/$app.o",$memoryObject)+$extra) }
        $undefined=Invoke-Tool nm @('-u',"$out/$name.ELF")
        # Preserve the actual executable only. Symbol/section metadata is not
        # needed by the bounded loader. Small programs fit /data; the expanded
        # shell uses the v4 persistent file bound.
        Invoke-Tool strip @('--strip-all',"$out/$name.ELF")
        if ($app -eq 'shell') {
            # The loader needs the ELF/program headers and sole LOAD segment.
            # Keep a disassembly before removing unused section-table metadata.
            Invoke-Tool objdump @('-d',"$out/$name.ELF") | Set-Content -Encoding ASCII "$out/$name.disassembly.txt"
            $minimal=[IO.File]::ReadAllBytes((Join-Path $ProjectRoot "$out/$name.ELF"))
            $programAt=[int][BitConverter]::ToUInt64($minimal,32)
            if ($programAt -lt 64 -or $programAt+56 -gt $minimal.Length -or [BitConverter]::ToUInt16($minimal,56) -ne 1 -or
                [BitConverter]::ToUInt32($minimal,$programAt) -ne 1 -or [BitConverter]::ToUInt64($minimal,$programAt+8) -ne 0) { throw 'Unexpected shell LOAD layout' }
            $storedBytes=[int][BitConverter]::ToUInt64($minimal,$programAt+32)
            if ($storedBytes -lt $programAt+56 -or $storedBytes -gt $limit -or $storedBytes -gt $minimal.Length) { throw 'Invalid shell LOAD extent' }
            foreach ($index in (40..47)+(58..63)) { $minimal[$index]=0 }
            [byte[]]$compact=New-Object byte[] $storedBytes;[Array]::Copy($minimal,$compact,$storedBytes)
            [IO.File]::WriteAllBytes((Join-Path $ProjectRoot "$out/$name.ELF"),$compact)
        }
        $headers=Invoke-Tool readelf @('-h','-l','-d',"$out/$name.ELF")
        $headers | Set-Content -Encoding ASCII "$out/$name.readelf.txt"
        $text=$headers -join "`n"
        if ($text -notmatch 'Class:\s+ELF64' -or $text -notmatch 'Machine:\s+AArch64' -or
            $text -notmatch 'Type:\s+EXEC' -or $text -notmatch 'Data:.*little endian' -or
            $text -cmatch 'INTERP|NEEDED|DYNAMIC' -or $undefined) { throw "Invalid user ELF: $name" }
        $bytes=[IO.File]::ReadAllBytes((Join-Path $ProjectRoot "$out/$name.ELF"))
        if (!$bytes.Length -or $bytes.Length -gt $limit) { throw "$name exceeds its configured executable bound" }
        $phoff=[BitConverter]::ToUInt64($bytes,32)
        $phnum=[BitConverter]::ToUInt16($bytes,56)
        $expectedFlags=if ($segmented) { 5,4,6 } else { 5 }
        if ($phnum -ne $expectedFlags.Count -or $phoff -lt 64 -or $phoff -gt $bytes.Length-56*$phnum) {
            throw "$name unexpected program header table"
        }
        $base=0x2000000000L
        $priorEnd=$base
        for ($i=0; $i -lt $phnum; ++$i) {
            $at=[int]$phoff+56*$i
            $offset=[BitConverter]::ToUInt64($bytes,$at+8)
            $address=[BitConverter]::ToUInt64($bytes,$at+16)
            $stored=[BitConverter]::ToUInt64($bytes,$at+32)
            $memory=[BitConverter]::ToUInt64($bytes,$at+40)
            if ([BitConverter]::ToUInt32($bytes,$at) -ne 1 -or
                [BitConverter]::ToUInt32($bytes,$at+4) -ne $expectedFlags[$i] -or
                ($i -eq 0 -and ($offset -ne 0 -or $address -ne $base)) -or
                ($offset % 4096) -or ($address % 4096) -or $address -lt $priorEnd -or
                $address -ge $base+32768 -or $memory -gt $base+32768-$address -or
                !$stored -or $stored -gt $memory -or $offset -gt $bytes.Length -or $stored -gt $bytes.Length-$offset) {
                throw "$name unexpected LOAD geometry"
            }
            if ($app -eq 'elfchk' -and ($i -eq 2) -and $memory-$stored -lt 4096) { throw 'ELFCHK must exercise multi-page BSS' }
            $priorEnd=$address+$memory
        }
        if ($app -ne 'shell') { Invoke-Tool objdump @('-d',"$out/$name.ELF") | Set-Content -Encoding ASCII "$out/$name.disassembly.txt" }
        $layout=if ($segmented) { 'RX/RO/RW' } else { 'RX-only' }
        Write-Output "PASS: $name.ELF AArch64 freestanding $layout user executable, $($bytes.Length) bytes."
        ++$built
    }
    if (!$built) { throw "Unknown application: $Only" }
} finally { Pop-Location }
