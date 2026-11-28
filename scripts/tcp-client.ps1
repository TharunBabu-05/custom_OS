# One-shot TCP client for TCPSRV.ELF: connect, send a line, close the
# write side, print the echoed reply. Run it from Windows PowerShell.
[CmdletBinding()]
param([string]$Address='192.0.2.2',[int]$Port=7000,[string]$Text='hello from windows',[int]$TimeoutMs=5000)
$ErrorActionPreference='Stop'
$client=[Net.Sockets.TcpClient]::new()
try {
    $connect=$client.ConnectAsync($Address,$Port)
    if (!$connect.Wait($TimeoutMs)) { throw "No answer from ${Address}:$Port within $TimeoutMs ms. Is TCPSRV.ELF listening?" }
    $client.ReceiveTimeout=$TimeoutMs
    $stream=$client.GetStream()
    $bytes=[Text.Encoding]::ASCII.GetBytes($Text)
    $stream.Write($bytes,0,$bytes.Length)
    $client.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
    $reply=New-Object IO.MemoryStream
    $buffer=New-Object byte[] 512
    while (($n=$stream.Read($buffer,0,$buffer.Length)) -gt 0) { $reply.Write($buffer,0,$n) }
    $echo=[Text.Encoding]::ASCII.GetString($reply.ToArray())
    Write-Output "Sent $($bytes.Length) bytes, received $($reply.Length): $echo"
    if ($echo -cne $Text) { throw 'Echo differs from the sent text' }
    Write-Output 'PASS: TCP echo matched.'
} finally { $client.Dispose() }
