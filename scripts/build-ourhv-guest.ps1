[CmdletBinding()]
param([string]$OutputDirectory='build/ourhv')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
    Invoke-Tool gcc @('-c','-mcpu=cortex-a53','tests/ourhv_guest_start.S','-o',"$OutputDirectory/entry.o")
    Invoke-Tool gcc @('-std=c11','-Os','-Werror','-Wall','-Wextra','-ffreestanding','-fno-builtin','-fno-stack-protector',
        '-mstrict-align','-mgeneral-regs-only','-fno-pic','-mcpu=cortex-a53','-Iinclude','-c','tests/ourhv_guest.c','-o',"$OutputDirectory/guest.o")
    Invoke-Tool ld @('--build-id=none','--no-undefined','-z','max-page-size=4096','-T','tests/ourhv_guest.ld',
        '-o',"$OutputDirectory/guest.elf","$OutputDirectory/entry.o","$OutputDirectory/guest.o")
    Invoke-Tool objcopy @('-O','binary',"$OutputDirectory/guest.elf","$OutputDirectory/HVGUEST.BIN")
} finally { Pop-Location }
