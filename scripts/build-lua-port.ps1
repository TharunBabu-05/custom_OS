[CmdletBinding()]
param()
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out='build/lua-port'
    $version='5.4.9'
    $archive="$out/lua-$version.tar.gz"
    $source="$out/lua-$version/src"
    $digest='2335B6C582A52654F94612BF10D2F4672805D05329AA6568B1D8CD9E5C6FB8E6'
    New-Item -ItemType Directory -Force $out | Out-Null
    if (!(Test-Path -LiteralPath $archive)) {
        if ($env:OUROS_OFFLINE -eq '1') { throw "Offline Lua dependency missing: $archive" }
        Invoke-WebRequest -UseBasicParsing "https://www.lua.org/ftp/lua-$version.tar.gz" -OutFile "$archive.download"
        if ((Get-FileHash -LiteralPath "$archive.download").Hash -ne $digest) { throw 'Lua download checksum mismatch' }
        Move-Item -LiteralPath "$archive.download" -Destination $archive
    }
    if ((Get-FileHash -LiteralPath $archive).Hash -ne $digest) { throw 'Lua archive checksum mismatch' }
    & tar.exe -xf $archive -C $out
    if ($LASTEXITCODE) { throw 'Lua source extraction failed' }
    Copy-Item -LiteralPath "$out/lua-$version/doc/readme.html" -Destination "$out/LUALIC.HTM"
    $newlibLicense="$out/NEWLIB.TXT"
    $newlibHash='9A59B4EE3AF067045FE0EA78786201C42D54756FE48CBCCF44F3DFC398474717'
    if (!(Test-Path -LiteralPath $newlibLicense)) {
        if ($env:OUROS_OFFLINE -eq '1') { throw "Offline Newlib license missing: $newlibLicense" }
        $newlibRevision='1ed15161362b2eb5649b049b7ab0aaf8097bd43a'
        Invoke-WebRequest -UseBasicParsing "https://raw.githubusercontent.com/mirror/newlib-cygwin/$newlibRevision/COPYING.NEWLIB" -OutFile "$newlibLicense.download"
        if ((Get-FileHash -LiteralPath "$newlibLicense.download").Hash -ne $newlibHash) { throw 'Newlib license checksum mismatch' }
        Move-Item -LiteralPath "$newlibLicense.download" -Destination $newlibLicense
    }
    if ((Get-FileHash -LiteralPath $newlibLicense).Hash -ne $newlibHash) { throw 'Newlib license checksum mismatch' }
    New-Item -ItemType Directory -Force "$out/headers" | Out-Null
    @('#include "libc.h"','#define BUFSIZ 512','int getc(FILE *);',
      'FILE *freopen(const char *,const char *,FILE *);') | Set-Content -Encoding ASCII "$out/headers/stdio.h"
    $flags=@('-std=c11','-Os','-mcpu=cortex-a53','-ffreestanding','-ffunction-sections','-fdata-sections',
        '-fno-stack-protector','-Iinclude','-Iuser/runtime',"-I$out/headers","-I$source",'-Werror=implicit-function-declaration',
        '-Dfreopen=ouros_lua_freopen','-Dclock=ouros_lua_clock')
    $objects=@(foreach ($name in @('lapi','lauxlib','lcode','lcorolib','lctype','ldebug','ldo','ldump','lfunc','lgc',
        'llex','lmem','lobject','lopcodes','lparser','lstate','lstring','ltable','ltablib','ltm','lundump','lvm','lzio')) {
        $obj="$out/$name.o"
        Invoke-Tool gcc ($flags+@('-c',"$source/$name.c",'-o',$obj))
        $obj
    })
    Invoke-Tool gcc ($flags+@('-c','user/runtime/lua_port.c','-o',"$out/port.o"))
    Invoke-Tool gcc (@('-nostartfiles','-Wl,--gc-sections,--build-id=none,-z,max-page-size=4096',
        '-Wl,--defsym=__app_base=0x2070000000',"-Wl,-Map,$out/lua.map",
        '-T','user/runtime/user-segmented.ld','-o',"$out/LUA54.ELF",'build/apps/start.o',"$out/port.o")+
        $objects+@('build/apps/libuos.a','-lm','-lc','-lgcc'))
    Invoke-Tool strip @('--strip-all',"$out/LUA54.ELF")
    Write-Output "PASS: upstream Lua $version compiled for the OurOS runtime."
} finally { Pop-Location }
