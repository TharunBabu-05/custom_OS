# Write little-endian OSYM entries from the linked ELF's sized text symbols.
function Write-CompactSymbols([string]$Elf,[string]$Destination) {
    $rows=Invoke-Tool nm @('--defined-only','--numeric-sort','--print-size','--format=posix',$Elf)
    $functions=[Collections.Generic.SortedDictionary[uint64,object]]::new()
    foreach ($row in $rows) {
        if ($row -cnotmatch '^([ -~]{1,127}) [Tt] ([0-9a-f]+) ([0-9a-f]+)\s*$') { continue }
        $name=$Matches[1]
        $address=[Convert]::ToUInt64($Matches[2],16)
        $size=[Convert]::ToUInt64($Matches[3],16)
        if (!$size -or $size -gt [uint32]::MaxValue) { continue }
        if (!$functions.ContainsKey($address) -or $functions[$address].Size -lt $size) {
            $functions[$address]=@{Name=$name;Size=[uint32]$size}
        }
    }
    $path=$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
    $names=[IO.MemoryStream]::new()
    $writer=[IO.BinaryWriter]::new([IO.File]::Create($path))
    try {
        $writer.Write([Text.Encoding]::ASCII.GetBytes('OSYM'))
        $writer.Write([uint32]$functions.Count)
        foreach ($entry in $functions.GetEnumerator()) {
            $writer.Write($entry.Key)
            $writer.Write([uint32]$entry.Value.Size)
            $writer.Write([uint32]$names.Length)
            $label=[Text.Encoding]::ASCII.GetBytes($entry.Value.Name)
            $names.Write($label,0,$label.Length)
            $names.WriteByte(0)
        }
        $names.Position=0
        $names.CopyTo($writer.BaseStream)
    } finally {
        $writer.Dispose()
        $names.Dispose()
    }
}
