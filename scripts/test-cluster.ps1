# QEMU sockets stay on loopback. All guests use temporary disk copies.
[CmdletBinding(DefaultParameterSetName='Run')]
param(
    [Parameter(Mandatory,ParameterSetName='Fixtures')][switch]$Prepare,
    [Parameter(Mandatory,ParameterSetName='Run')][string]$Image,
    [Parameter(Mandatory)][string]$Fixtures,
    [Parameter(ParameterSetName='Run')][ValidateSet('all','developer','ssh','links','wireguard','raft','web','apps')][string]$Only='all'
)
$ErrorActionPreference='Stop'
$argsForTest=@('--fixtures',$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Fixtures))
if (!$Prepare) {
    $argsForTest+=@('--image',(Resolve-Path -LiteralPath $Image).Path,'--only',$Only)
}
& python "$PSScriptRoot/test-cluster.py" @argsForTest
if ($LASTEXITCODE) { throw "QEMU cluster verification failed with exit code $LASTEXITCODE" }
