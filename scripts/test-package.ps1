[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/app-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/package_format_host.c -o build/app-tests/test-package.exe
    if ($LASTEXITCODE -ne 0) { throw 'Package format test compilation failed' }
    & ./build/app-tests/test-package.exe
    if ($LASTEXITCODE -ne 0) { throw 'Package format tests failed' }
    # Package deltas (task 607).
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/package_delta_host.c lib/package_delta.c -o build/app-tests/test-package-delta.exe
    if ($LASTEXITCODE -ne 0) { throw 'Package delta test compilation failed' }
    & ./build/app-tests/test-package-delta.exe
    if ($LASTEXITCODE -ne 0) { throw 'Package delta tests failed' }
    python -c @"
import json, pathlib, runpy, struct, subprocess, sys, tempfile
signer = runpy.run_path('scripts/sign-elf.py')
repo_mod = runpy.run_path('scripts/build-repository.py')
openssl = repo_mod['default_openssl']()
def elf_stub(machine):
    b = bytearray(120)
    b[:7] = b'\x7fELF\x02\x01\x01'
    struct.pack_into('<HHIQQQIHHHHHH', b, 16, 2, machine, 1, 0x40000000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    struct.pack_into('<IIQQQQQQ', b, 64, 1, 5, 0, 0x40000000, 0x40000000, 120, 120, 4096)
    return bytes(b)
with tempfile.TemporaryDirectory(dir='build/app-tests') as tmp:
    d = pathlib.Path(tmp)
    key = d / 'key.pem'
    subprocess.run([openssl, 'genpkey', '-algorithm', 'EC', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-out', str(key)], check=True, capture_output=True)
    (d / 'arm.elf').write_bytes(elf_stub(183))
    (d / 'x64.elf').write_bytes(elf_stub(62))
    (d / 'rv64.elf').write_bytes(elf_stub(243))
    (d / 'note.txt').write_text('shared-data', encoding='ascii')
    manifest = d / 'manifest.json'
    manifest.write_text(json.dumps({'packages': [
        {'name': 'app', 'version': '1', 'arch': 'aarch64', 'files': {'main.elf': 'arm.elf'}},
        {'name': 'app', 'version': '1', 'arch': 'x86_64', 'files': {'main.elf': 'x64.elf'}},
        {'name': 'app', 'version': '1', 'arch': 'riscv64', 'files': {'main.elf': 'rv64.elf'}},
        {'name': 'data', 'version': '1', 'arch': 'any', 'files': {'note.txt': 'note.txt'}},
    ]}), encoding='utf-8')
    cat, pin = repo_mod['build'](manifest, key, openssl)
    assert cat[:9] == b'OUROSRP2\x04'
    (d / 'multi.opr').write_bytes(cat)
    bad = d / 'bad.json'
    bad.write_text(json.dumps({'packages': [{'name': 'app', 'version': '1', 'arch': 'x86_64', 'files': {'main.elf': 'arm.elf'}}]}), encoding='utf-8')
    try:
        repo_mod['build'](bad, key, openssl)
        raise AssertionError('Expected arch/e_machine mismatch failure')
    except ValueError:
        pass
    disc, dpin = repo_mod['build_discovery']([f'x86_64:/x64.opr:{d / \"multi.opr\"}', f'aarch64:/arm64.opr:{d / \"multi.opr\"}'], key, openssl)
    assert disc[:9] == b'OUROSIX2\x02' and pin == dpin and len(disc) == 80 + 2 * 96 + 64
    key2 = d / 'key2.pem'
    subprocess.run([openssl, 'genpkey', '-algorithm', 'EC', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-out', str(key2)], check=True, capture_output=True)
    rot, old_pin, new_pin = repo_mod['build_rotation'](key, key2, 7, True, openssl)
    assert rot[:8] == b'OUROSKR1' and len(rot) == 272 and struct.unpack_from('<II', rot, 8) == (7, 1)
    assert len(old_pin) == 64 and len(new_pin) == 64 and old_pin != new_pin
    img = bytearray(128)
    img[56:60] = b'ARM\x64'
    (d / 'ouros.img').write_bytes(bytes(img))
    (d / 'config.txt').write_text('arm_64bit=1\n', encoding='ascii')
    rel, rpin = repo_mod['build_release'](['OUROS.IMG=' + str(d / 'ouros.img'), 'CONFIG.TXT=' + str(d / 'config.txt')], 2, 'aarch64', key2, openssl)
    assert rel[:8] == b'OUROSOS1' and struct.unpack_from('<IBB', rel, 8) == (2, 1, 2) and len(rpin) == 64
    # A full-size release must fit its header, file row and signature too.
    limit = 4 * 1024 * 1024
    img.extend(bytes(limit - 80 - 60 - 64 - len(img)))
    (d / 'ouros.img').write_bytes(img)
    rel, _ = repo_mod['build_release'](['OUROS.IMG=' + str(d / 'ouros.img')], 3, 'aarch64', key2, openssl)
    assert len(rel) == limit
    try:
        repo_mod['build_release'](['OUROS.IMG=' + str(d / 'ouros.img'),
                                   'CONFIG.TXT=' + str(d / 'config.txt')], 4, 'aarch64', key2, openssl)
        raise AssertionError('Expected aggregate release size rejection')
    except ValueError as exc:
        assert 'exceeds 4 MiB limit' in str(exc)
    (d / 'bad.img').write_bytes(b'\x00' * 128)
    try:
        repo_mod['build_release'](['OUROS.IMG=' + str(d / 'bad.img')], 3, 'aarch64', key2, openssl)
        raise AssertionError('Expected OUROS.IMG ARM64 magic rejection')
    except ValueError:
        pass
print('PASS: build-repository.py v2 catalogs, OUROSIX2 discovery, OUROSKR1 rotation, and OUROSOS1 releases verified.')
"@
    if ($LASTEXITCODE -ne 0) { throw 'Repository builder multi-arch checks failed' }
} finally { Pop-Location }
