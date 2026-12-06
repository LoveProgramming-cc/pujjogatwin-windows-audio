"""Build the x64 Pujjogatwin development package with an EWDK directory or mounted ISO."""
import argparse
import ctypes
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
VERSION = "10.0.26100.0"

def build(ewdk):
    # Child compiler faults must be reported to the build log in unattended use.
    kernel = ctypes.windll.kernel32
    kernel.SetErrorMode(kernel.GetErrorMode() | 0x0001 | 0x0002 | 0x8000)
    programs = ewdk / "Program Files"
    sdk = programs / "Windows Kits/10"
    msvc = next((programs / "Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC").glob("14.*"))
    host = msvc / "bin/Hostx64/x64"
    out = ROOT / "build/pujjogatwin"
    tmp = out / "obj"
    tmp.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TMP=str(tmp), TEMP=str(tmp), VSCMD_SKIP_SENDTELEMETRY="1", VSCMD_ARG_no_logo="1")
    env["PATH"] = str(host) + os.pathsep + env["PATH"]
    def run(args):
        subprocess.run([str(x) for x in args], cwd=tmp, env=env, check=True)
    run([sys.executable, "-B", ROOT / "tools/tplg_gen_puj.py"])
    includes = [msvc/"include", *(sdk/"Include"/VERSION/p for p in ("km","shared","um","ucrt")),
                sdk/"Include/wdf/kmdf/1.31", ROOT/"src"]
    compile_flags = ["/nologo","/c","/kernel","/GS","/Gy","/W3","/O2","/Zp8","/D_AMD64_",
                     "/DAMD64","/D_WIN64","/DNTDDI_VERSION=0x0A000008","/D_WIN32_WINNT=0x0A00",
                     "/DWINVER=0x0A00","/DKMDF_VERSION_MAJOR=1","/DKMDF_VERSION_MINOR=31",
                     "/DCSSST_BUILD_PUJ","/DNTSTRSAFE_LIB", *("/I"+str(i) for i in includes)]
    codec = ROOT/"codec/rt5682s/rt5682s"
    targets = [
        ("pujaudio", sorted((ROOT/"src").glob("*.cpp")) + sorted((ROOT/"src/dsp").glob("*.cpp")),
         ["portcls","stdunk"], "DriverEntry", ROOT/"inf/pujaudio.inf"),
        ("pujamp", [ROOT/"pujamp/amp.c"], ["wdfdriverentry","wdfldr"], "FxDriverEntry", ROOT/"pujamp/pujamp.inf"),
        ("rt5682s", [codec/"rt5682s.c",codec/"spb.c"], ["wdfdriverentry","wdfldr"], "FxDriverEntry", codec/"rt5682s.inf")]
    for name, files, libs, entry, inf in targets:
        folder = out/name
        folder.mkdir(exist_ok=True)
        objects = []
        for source in files:
            obj = tmp/f"{name}-{source.stem}.obj"
            run([host/"cl.exe", *compile_flags, "/Fo"+str(obj), source])
            objects.append(obj)
        libraries = [*libs, "ntoskrnl","hal","wmilib","ntstrsafe","BufferOverflowK"]
        run([host/"link.exe","/nologo","/driver","/subsystem:native,10.00","/machine:x64","/nodefaultlib",
             "/dynamicbase","/nxcompat","/integritycheck","/incremental:no","/entry:"+entry,
             "/out:"+str(folder/f"{name}.sys"),"/libpath:"+str(sdk/"Lib"/VERSION/"km/x64"),
             "/libpath:"+str(sdk/"Lib/wdf/kmdf/x64/1.31"),*objects, *(lib+".lib" for lib in libraries)])
        shutil.copy2(inf,folder/inf.name)
    for asset in ("puj-adln.ri","sof-adl-rt1019-rt5682.tplg","puj-io.bin"):
        shutil.copy2(ROOT/"firmware/adln"/asset, out/"pujaudio"/asset)
    csc = Path(os.environ["SystemRoot"]) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
    run([csc, "/nologo", "/target:winexe", "/platform:x64", "/optimize+", "/codepage:65001",
         "/reference:System.Windows.Forms.dll", "/reference:System.Drawing.dll",
         "/reference:System.ServiceProcess.dll", "/out:" + str(out/"pujaudio/PujAudioTray.exe"),
         ROOT/"tray/AudioTray.cs"])
    shutil.copy2(ROOT/"tools/Install-AudioPackage.ps1", out)
    print(out)

if __name__ == "__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("ewdk",type=Path)
    build(parser.parse_args().ewdk.resolve())
