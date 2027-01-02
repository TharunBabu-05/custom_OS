[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/uloc-tests | Out-Null
    $vectors='build/uloc-tests/vectors.txt'
    # Python scripts: counts from Python's own tokenizer.
    python scripts/uloc-vectors.py $vectors
    if ($LASTEXITCODE) { throw 'uloc Python vector generation failed' }
    # PowerShell scripts: counts from PowerShell's own tokenizer. A line is
    # code when a token other than a comment or newline touches it.
    $lines=foreach ($file in Get-ChildItem scripts -Filter *.ps1 | Sort-Object Name) {
        $text=[IO.File]::ReadAllText($file.FullName)
        $errors=$null
        $tokens=[System.Management.Automation.PSParser]::Tokenize($text,[ref]$errors)
        $rows=$text -split "`n"
        if ($text.EndsWith("`n")) { $rows=$rows[0..($rows.Count-2)] }
        $code=@{}; $comment=@{}
        foreach ($token in $tokens) {
            if ($token.Type -eq 'NewLine') { continue }
            $set=if ($token.Type -eq 'Comment') { $comment } else { $code }
            for ($row=$token.StartLine; $row -le $token.EndLine; ++$row) { $set[$row]=$true }
        }
        $blank=0; $comments=0; $codes=0
        for ($i=0; $i -lt $rows.Count; ++$i) {
            if ($rows[$i] -match '^[ \t\r\f\v]*$') { ++$blank } elseif ($code[$i+1]) { ++$codes } else { ++$comments }
        }
        "scripts/$($file.Name) $blank $comments $codes"
    }
    [IO.File]::AppendAllText((Join-Path $ProjectRoot $vectors),(($lines -join "`n")+"`n"))
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/uloc_host.c user/runtime/sloc.c -o build/uloc-tests/test-uloc.exe
    if ($LASTEXITCODE) { throw 'uloc test compilation failed' }
    & build/uloc-tests/test-uloc.exe $vectors
    if ($LASTEXITCODE) { throw 'uloc cases failed' }
} finally { Pop-Location }
