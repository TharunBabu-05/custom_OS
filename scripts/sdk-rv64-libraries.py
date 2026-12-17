"""Build a signed application and its two-level RV64 boot library graph."""
import json
from pathlib import Path
import struct
import subprocess

ROOT=Path(__file__).resolve().parents[1]


def prepare(folder,cc,repository):
    folder.mkdir()
    def source(name,code):
        path=folder/name
        path.write_text(code,encoding="ascii")
        return path

    flags=[cc,"--target=riscv64-none-elf","-march=rv64gc","-mabi=lp64","-mcmodel=medany",
           "-mno-relax","-msmall-data-limit=0","-nostdlib","-fuse-ld=lld",f"-B{cc.parent}",
           "-ffreestanding","-fno-stack-protector",
           "-Wl,--hash-style=sysv,-z,norelro,-T,user/runtime/user-riscv64-pie.ld"]
    def library(path,unit,*dependencies):
        subprocess.run([*flags,"-fPIC",f"-Wl,-shared,-Bdynamic,-soname,{path.name},-e,0,--no-undefined",
                        unit,*dependencies,"-o",path],check=True,cwd=ROOT)

    base,top=(folder/name for name in ("libbase.so","libtop.so"))
    library(base,source("base.c","int sdk_base(void) { return 19; }\n"))
    library(top,source("top.c","extern int sdk_base(void);\nint sdk_top(void) { return sdk_base()+23; }\n"),base)
    runtime=ROOT/"build/riscv64-virt/libuos.so"
    app=folder/"GRAPH.ELF"
    unit=source("app.c",'extern int sdk_top(void);\nextern int puts(const char *);\n'
                'int app_main(void) { if (sdk_top()!=42) return 1; puts("PASS: signed RV64 library graph."); return 0; }\n')
    subprocess.run([*flags,"-fPIE","-Wl,-pie,--no-dynamic-linker,-Bdynamic,--allow-shlib-undefined",ROOT/"user/runtime/start-riscv64.S",
                    unit,top,runtime,"-o",app],check=True,cwd=ROOT)
    variants={name:folder/name for name in ("cycle","reloc")}
    for path in variants.values():
        path.mkdir()
    cycle=variants["cycle"]/base.name
    library(cycle,source("cycle.c","extern int sdk_top(void);\nint sdk_base(void) { return sdk_top(); }\n"),top)
    bad=variants["reloc"]/top.name
    data=bytearray(top.read_bytes())
    sections=struct.unpack_from("<Q",data,40)[0]
    size,count=struct.unpack_from("<HH",data,58)
    for index in range(count):
        at=sections+index*size
        if struct.unpack_from("<I",data,at+4)[0]==4 and struct.unpack_from("<Q",data,at+32)[0]>=24:
            offset=struct.unpack_from("<Q",data,at+24)[0]
            struct.pack_into("<I",data,offset+8,0xff)
            break
    else:
        raise ValueError("RV64 test library has no relocation to mutate")
    bad.write_bytes(data)
    openssl=repository["default_openssl"]()
    key=folder/"graph.key"
    subprocess.run([openssl,"ecparam","-name","prime256v1","-genkey","-noout","-out",key],check=True)
    manifest=source("graph.json",json.dumps({"packages":[
        {"name":"sdkgraph","version":"1","arch":"riscv64","files":{"main.elf":str(app)}}]}))
    bundle,pin=repository["build"](manifest,key,openssl)
    catalog=folder/"GRAPH.OPR";catalog.write_bytes(bundle)
    trust=source("GRAPH.TXT",pin)
    return (catalog,trust),{"good":(top,base,runtime),"missing":(top,runtime),
                            "cycle":(top,cycle,runtime),"reloc":(bad,base,runtime)}
