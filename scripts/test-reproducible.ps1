# Compare clean builds from two independently staged source roots.
[CmdletBinding()]
param([switch]$KeepFiles)
. "$PSScriptRoot/windows-tools.ps1"
. "$PSScriptRoot/reproducible.ps1"
$sourceRoot=$ProjectRoot
$buildRoot=(New-Item -ItemType Directory -Force (Join-Path $sourceRoot 'build')).FullName
$testRoot=(New-Item -ItemType Directory (Join-Path $buildRoot ('repro-'+[guid]::NewGuid().ToString('N').Substring(0,12)))).FullName
$previousEpoch=$env:SOURCE_DATE_EPOCH
$previousCommit=$env:OUROS_SOURCE_COMMIT
$culture=[Threading.Thread]::CurrentThread.CurrentCulture
if (!$env:SOURCE_DATE_EPOCH) { $env:SOURCE_DATE_EPOCH='1794096000' }
if ([string]::IsNullOrWhiteSpace($env:OUROS_SOURCE_COMMIT)) {
    $env:OUROS_SOURCE_COMMIT=Get-OurOSSourceCommit $sourceRoot
}
$null=Get-OurOSBuildTime
$report=Join-Path $buildRoot 'reproducible-sha256.txt'
$stages=@()

function New-SourceRoot([string]$Name,[string[]]$Files,[datetime]$Mtime) {
    $stage=(New-Item -ItemType Directory (Join-Path $testRoot $Name)).FullName
    foreach ($file in $Files) {
        $old=Join-Path $sourceRoot $file
        $new=Join-Path $stage $file
        if (!(Test-Path -LiteralPath $old -PathType Leaf)) { continue }
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($new)) | Out-Null
        [IO.File]::Copy($old,$new)
        [IO.File]::SetLastWriteTimeUtc($new,$Mtime)
    }
    New-Item -ItemType Junction -Path (Join-Path $stage '.dist') -Target (Join-Path $sourceRoot '.dist') | Out-Null
    return $stage
}

function Build-Hashes([string]$Root) {
    Push-Location $Root
    try {
        $options=@{Console='header';DataVersion=5;BuildOnly=$true;KeepBuildFiles=$true;CompressBootAssets=$true;CrashSymbols=$true}
        $result=@(& (Join-Path $Root 'scripts/image-rpi5.ps1') @options)
        $line=$result | Where-Object { $_ -like 'IMAGE: *' } | Select-Object -Last 1
        if (!$line) { throw 'Independent image build did not produce an image' }
        $sha=[ordered]@{}
        $sha['disk.img']=(Get-FileHash -LiteralPath $line.Substring(7)).Hash
        foreach ($name in 'kernel.elf','ouros-rpi5.img','ouros-rpi5-boot-files.zip') {
            $sha[$name]=(Get-FileHash -LiteralPath (Join-Path $Root "build/rpi5-header/$name")).Hash
        }
        foreach ($file in (Get-OurOSOrderedFiles (Join-Path $Root 'build/apps'))) {
            if ($file.Extension -in '.ELF','.SO','.a','.SYM') {
                $sha["apps/$($file.Name)"]=(Get-FileHash -LiteralPath $file.FullName).Hash
            }
        }
        return $sha
    } finally { Pop-Location }
}

try {
    $sourceFiles=@(& git -C $sourceRoot -c core.quotepath=false ls-files --cached --others --exclude-standard)
    if ($LASTEXITCODE -or !$sourceFiles.Count) { throw 'Cannot enumerate reproducibility inputs' }
    # The two paths differ in length as well as their source mtimes.
    $stages+=New-SourceRoot 'a' $sourceFiles ([datetime]'2022-01-01Z')
    $stages+=New-SourceRoot 'second' $sourceFiles ([datetime]'2024-02-01Z')
    [Threading.Thread]::CurrentThread.CurrentCulture=[Globalization.CultureInfo]::GetCultureInfo('en-US')
    $a=Build-Hashes $stages[0]
    [Threading.Thread]::CurrentThread.CurrentCulture=[Globalization.CultureInfo]::GetCultureInfo('sv-SE')
    $b=Build-Hashes $stages[1]
    $names=@($a.Keys)+@($b.Keys) | Sort-Object -Unique
    $mismatched=@($names | Where-Object { $a[$_] -cne $b[$_] })
    if ($mismatched.Count) { throw "Reproducible artifact mismatch: $($mismatched -join ', ')" }
    @("# SOURCE_DATE_EPOCH=$env:SOURCE_DATE_EPOCH";foreach ($name in $a.Keys) { "$($a[$name])  $name" }) |
        Set-Content -Encoding ASCII -LiteralPath $report
    Write-Output "PASS: $($a.Count) independent build hashes match. $report"
} finally {
    [Threading.Thread]::CurrentThread.CurrentCulture=$culture
    $env:SOURCE_DATE_EPOCH=$previousEpoch
    $env:OUROS_SOURCE_COMMIT=$previousCommit
    if ($KeepFiles) { Write-Output "Build roots: $testRoot" }
    else {
        foreach ($stage in $stages) {
            # Remove the links themselves before removing the temporary source trees.
            [IO.Directory]::Delete((Join-Path $stage '.dist'))
        }
        $absolute=[IO.Path]::GetFullPath($testRoot)
        if ([IO.Path]::GetDirectoryName($absolute) -cne $buildRoot -or
            [IO.Path]::GetFileName($absolute) -cnotmatch '^repro-[0-9a-f]{12}$') { throw 'Unexpected temporary build root' }
        Remove-Item -LiteralPath $absolute -Recurse -Force
    }
}
