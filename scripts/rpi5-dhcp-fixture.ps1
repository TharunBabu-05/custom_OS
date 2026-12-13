# Single-device DHCP acceptance on an isolated, direct Windows-to-Pi cable.
[CmdletBinding(DefaultParameterSetName='Cable')]
param(
    [Parameter(Mandatory,ParameterSetName='Cable')][string]$InterfaceAlias,
    [Parameter(ParameterSetName='Cable')][ValidateSet('Ack','Rebind','Nak','Silence')][string]$Mode='Ack',
    [Parameter(ParameterSetName='Cable')][ValidateRange(30,300)][int]$TimeoutSeconds=120,
    [Parameter(ParameterSetName='Cable')][ValidateRange(10,300)][uint32]$LeaseSeconds=80,
    [Parameter(ParameterSetName='Cable')][ValidateRange(1,299)][uint32]$T1Seconds=25,
    [Parameter(ParameterSetName='Cable')][ValidateRange(2,299)][uint32]$T2Seconds=55,
    [Parameter(ParameterSetName='Cable')][switch]$AdvertiseRouter,
    [Parameter(ParameterSetName='Cable')][switch]$TemporaryFirewallRule,
    [Parameter(Mandatory,ParameterSetName='SelfTest')][switch]$SelfTest
)
$ErrorActionPreference='Stop'
Add-Type -Path (Join-Path $PSScriptRoot 'rpi5-dhcp-fixture.cs')
if ($SelfTest) { [OurOS.DhcpFixture]::SelfTest(); return }
if ($T1Seconds -ge $T2Seconds -or $T2Seconds -ge $LeaseSeconds) {
    throw 'The timers must satisfy 0 < T1Seconds < T2Seconds < LeaseSeconds.'
}
$rule=$null
try {
    $index=[OurOS.DhcpFixture]::WaitForCable($InterfaceAlias,15)
    if ($TemporaryFirewallRule) {
        $rule='OurOS-DHCP-'+[guid]::NewGuid().ToString('N')
        $options=@{
            Name=$rule
            DisplayName='OurOS direct DHCP test'
            Direction='Inbound'
            Action='Allow'
            Protocol='UDP'
            LocalPort=67
            RemotePort=68
            InterfaceAlias=$InterfaceAlias
        }
        New-NetFirewallRule @options | Out-Null
    }
    [OurOS.DhcpFixture]::Run($InterfaceAlias,$index,$Mode,$TimeoutSeconds,$LeaseSeconds,$T1Seconds,$T2Seconds,$AdvertiseRouter.IsPresent)
} catch {
    Write-Error $_.Exception.GetBaseException().Message -ErrorAction Continue
    exit 1
} finally {
    if ($rule) { Remove-NetFirewallRule -Name $rule -ErrorAction SilentlyContinue }
}
