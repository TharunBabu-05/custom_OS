"""Build the pinned Yxml parser and its upstream token driver for OurOS."""
import hashlib
from pathlib import Path
import subprocess
import urllib.request
import xml.etree.ElementTree as ET

REVISION = "f9438757fc49b9f86961ddb55ae430e36bb88ebb"
FILES = {
    "yxml.c": "595f0a64e0d98a1d7ed2abb3c4962a13b29dbfeda15ce440c9458455339509f2",
    "yxml.h": "6f79158a3811bf1fab575ef512b91ffc87a795f070b562f7fb6bcbf71fdd9078",
    "test/test.c": "7c279ae229f4505ed8e656c2002f0911f9cebd1aab117ff727db420820fc3b87",
}
DOCUMENTS = {"VALID.XML": b'<root><item id="17">alpha &amp; beta</item></root>',
             "BROKEN.XML": b"<root><item></root>", "SHORT.XML": b"<root>"}
EXPECTED = {
    "VALID.XML": ["elemstart root", "elemstart item", "attrstart id", "attrval 17",
                  "attrend", "content alpha & beta", "elemend", "elemend", "ok"],
    "BROKEN.XML": ["elemstart root", "elemstart item", "error"],
    "SHORT.XML": ["elemstart root", "error"],
}


def prepare(folder, host_cc):
    folder.mkdir()
    for name, expected in FILES.items():
        url = f"https://g.blicky.net/yxml.git/plain/{name}?id={REVISION}"
        with urllib.request.urlopen(url, timeout=30) as response:
            data = response.read(65537)
        if hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"Yxml source hash mismatch for {name}")
        (folder / Path(name).name).write_bytes(data)
    host = folder / "yxml-host.exe"
    subprocess.run([host_cc, "-std=c11", "-I", folder, folder / "yxml.c", folder / "test.c",
                    "-o", host], check=True)
    for name, payload in DOCUMENTS.items():
        (folder / name).write_bytes(payload)
        parsed = subprocess.check_output([host], input=payload).decode("ascii").strip().splitlines()
        if parsed != EXPECTED[name]:
            raise ValueError(f"Upstream Yxml token output differs for {name}: {parsed}")
        try:
            xml = ET.fromstring(payload)
        except ET.ParseError:
            if name == "VALID.XML":
                raise
        else:
            if name != "VALID.XML" or xml.findtext("item") != "alpha & beta" or xml[0].get("id") != "17":
                raise ValueError(f"Independent XML validation failed for {name}")
    shim = folder / "shim"
    shim.mkdir()
    (shim / "string.h").write_text('#include "libc.h"\n', encoding="ascii")
    (shim / "stdlib.h").write_text('#include "libc.h"\n', encoding="ascii")
    (shim / "stdio.h").write_text('#include "libc.h"\n#define EOF (-1)\n#define stdin 0\n'
                                 'int fixture_getc(void);\n#define getc(stream) fixture_getc()\n', encoding="ascii")
    (shim / "inttypes.h").write_text('#if __SIZEOF_LONG__ == 8\n#define PRIu64 "lu"\n'
                                    '#else\n#define PRIu64 "llu"\n#endif\n#define PRIu32 "u"\n', encoding="ascii")
    adapter = folder / "driver.c"
    adapter.write_text('''#include "user.h"
#include "libc.h"
#define main upstream_main
#include "test.c"
#undef main

static int64_t input;
int fixture_getc(void)
{
    static unsigned char buffer[7];
    static unsigned pos, count;
    if (pos == count) {
        int64_t result = uos_read(input, buffer, sizeof(buffer));
        if (result < 0) { exit(2); }
        if (!result) { return EOF; }
        count = (unsigned)result;
        pos = 0;
    }
    return buffer[pos++];
}

int app_main(void)
{
    char path[64];
    if (uos_arg(1, path, sizeof(path)) <= 0) { return 2; }
    input = uos_open(path, UOS_READ);
    if (input < 0) { return 2; }
    return upstream_main(1, NULL);
}
''', encoding="ascii")
    return tuple(folder / name for name in DOCUMENTS)


def verify(guest):
    for name, expected in EXPECTED.items():
        start = len(guest.lines)
        guest.app(f"run /boot/XMLTEST.ELF /boot/{name}")
        actual = [line for line in guest.lines[start:] if line and
                  not line.startswith(("user:/", "child exit="))]
        if actual != expected:
            raise ValueError(f"{name}: guest XML tokens {actual!r}, expected {expected!r}")
