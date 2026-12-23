"""Generate boot fixtures and compare the native image decoder with known pixels."""
import argparse
from contextlib import nullcontext
import ctypes


import os
from pathlib import Path
import shutil
import struct
import subprocess
import zlib

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/desktop-check"
PASSES = ((0,0,8,8),(4,0,8,8),(0,4,4,8),(2,0,4,4),(0,2,2,4),(1,0,2,2),(0,1,1,2))

def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

def png(w, h, depth, kind, scan, ancillary=b"", interlace=0):
    header = struct.pack(">IIBBBBB", w, h, depth, kind, 0, 0, interlace)
    data = zlib.compress(scan)
    split = len(data)//2
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + ancillary +
            chunk(b"IDAT", data[:split]) + chunk(b"IDAT", data[split:]) + chunk(b"IEND", b""))

def filter_row(row, previous, step, mode):
    result = bytearray([mode])
    for i, value in enumerate(row):
        left = row[i-step] if i >= step else 0
        above = previous[i] if previous else 0
        corner = previous[i-step] if previous and i >= step else 0
        prediction = left + above - corner
        paeth = min((left, above, corner), key=lambda n: abs(prediction-n))
        result.append((value-(0,left,above,(left+above)//2,paeth)[mode]) & 255)
    return result

def argb(pixel):
    r, g, b, a = pixel
    return a << 24 | r << 16 | g << 8 | b

def bmp(w, h, rows, top):
    stride = (3*w+3) & ~3
    packed = [b"".join(bytes((b, g, r)) for r,g,b,_ in row) + bytes(stride-3*w) for row in rows]
    pixels = b"".join(packed if top else reversed(packed))
    header = struct.pack("<IiiHHIIiiII", 40,w,-h if top else h,1,24,0,len(pixels),0,0,0,0)
    return b"BM"+struct.pack("<IHHI",54+len(pixels),0,0,54)+header+pixels

def fixtures():
    colors = [(230,55,65,255),(50,210,120,255)]
    rows = [[colors[x//32] for x in range(64)] for _ in range(48)]
    scan = b"".join(b"\0"+b"".join(map(bytes, row)) for row in rows)
    (OUT / "QTESTIMG.BIN").write_bytes(png(64,48,8,6,scan))
    (OUT / "QTESTBMP.BIN").write_bytes(bmp(64,48,rows,True))
    # Wallpaper fixture small enough that its raw conversion (16 + 32*16*4
    # bytes) fits a 4 KiB RAMFS file in /tmp; same red/green halves.
    small = [[colors[x//16] for x in range(32)] for _ in range(16)]
    (OUT / "QTESTWAL.BIN").write_bytes(png(32,16,8,6,b"".join(b"\0"+b"".join(map(bytes, row)) for row in small)))
    return colors

class Info(ctypes.Structure):
    _fields_ = [("width", ctypes.c_uint32), ("height", ctypes.c_uint32), ("scratch", ctypes.c_size_t)]

def compiler_directory(compiler):
    resolved = shutil.which(compiler)
    candidate = Path(resolved) if resolved else Path(compiler)
    if not candidate.is_absolute():
        candidate = ROOT / candidate
    parent = candidate.resolve().parent if candidate.exists() else None
    return parent if parent and parent.is_dir() else None


def verify(compiler):
    library = OUT / "image-decoder.dll"
    compiler_dir = compiler_directory(compiler)
    env = os.environ.copy()
    if compiler_dir is not None:
        path_value = env.get("PATH", "")
        env["PATH"] = f"{compiler_dir}{os.pathsep}{path_value}" if path_value else str(compiler_dir)
    subprocess.run([compiler, "-O2", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Iinclude",
                    "-shared", "lib/image_decode.c", "lib/compress.c", "-o", str(library)],
                   cwd=ROOT, env=env, check=True)
    dll_scope = (
        os.add_dll_directory(str(compiler_dir))
        if compiler_dir is not None and hasattr(os, "add_dll_directory")
        else nullcontext()
    )
    with dll_scope:
        c = ctypes.CDLL(str(library))
    c.image_probe.restype = ctypes.c_bool
    c.image_probe.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(Info)]
    c.image_decode.restype = ctypes.c_bool
    c.image_decode.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t,
                               ctypes.c_void_p, ctypes.c_size_t]
    def check(image, w, h, pixels):
        info = Info()
        assert c.image_probe(image,len(image),ctypes.byref(info)) and (info.width,info.height)==(w,h)
        scratch = ctypes.create_string_buffer(info.scratch)
        result = (ctypes.c_uint32 * (w*h+2))()
        result[0] = result[-1] = 0xdeadbeef
        dest = ctypes.byref(result,4)
        assert not c.image_decode(image,len(image),dest,w*h-1,scratch,info.scratch)
        assert c.image_decode(image,len(image),dest,w*h,scratch,info.scratch)
        assert result[0]==result[-1]==0xdeadbeef and list(result)[1:-1]==pixels
        assert not c.image_probe(image,len(image)-1,ctypes.byref(info))
    w,h=11,9
    rgba = [[(13*x,17*y,7*(x+y),255-x-y) for x in range(w)] for y in range(h)]
    expected = list(map(argb,(p for row in rgba for p in row)))
    rows = [b"".join(map(bytes,row)) for row in rgba]
    scan = b"".join(filter_row(row,rows[i-1] if i else b"",4,i%5) for i,row in enumerate(rows))
    check(png(w,h,8,6,scan),w,h,expected)
    adam = b"".join(b"\0"+b"".join(bytes(rgba[y][x]) for x in range(x0,w,dx))
                    for x0,y0,dx,dy in PASSES if x0<w for y in range(y0,h,dy))
    check(png(w,h,8,6,adam,interlace=1),w,h,expected)
    table=chunk(b"PLTE",b"\xff\0\0\0\xff\0")+chunk(b"tRNS",b"\xff\x80")
    check(png(4,1,1,3,b"\0\x50",table),4,1,[0xffff0000,0x8000ff00,0xffff0000,0x8000ff00])
    opaque=[p | 0xff000000 for p in expected]
    check(bmp(w,h,rgba,False),w,h,opaque)
    check(bmp(w,h,rgba,True),w,h,opaque)
    broken=bytearray(png(w,h,8,6,scan))
    broken[30]^=1
    assert not c.image_probe(bytes(broken),len(broken),ctypes.byref(Info()))
    print("PASS: PNG filters, split IDAT, Adam7, palette transparency, CRC rejection, and guarded BMP scanlines.")

if __name__ == "__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--host-compiler",default=str(ROOT/".dist/host-gcc15/mingw64/bin/gcc.exe"))
    args=parser.parse_args()
    OUT.mkdir(parents=True,exist_ok=True)
    fixtures()
    verify(args.host_compiler)
