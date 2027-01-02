"""Makes dist/PSP-Recomp-3DS.exe, on Windows with MinGW's gcc, CMake, Ninja, PyInstaller and Pillow (.github/workflows/exe.yml does).
Inside go Python, these sources, and the programs the installer runs. Nothing of any game."""
import hashlib, io, os, shutil, subprocess, sys, tarfile, urllib.request, zipfile
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]; sys.path.insert(0, str(ROOT)); from instalar import STUB; W = ROOT / "build/exe"; BIN = W / "bin"; REPO = W / "repo"
GET = {"makerom": ("https://github.com/3DSGuy/Project_CTR/releases/download/makerom-v0.19.0/makerom-v0.19.0-win_x86_64.zip", "88df4455e60556374e202d507f54ee03fac7493ec9554ab853157524b6d69db0"),
       "bannertool": ("https://github.com/carstene1ns/3ds-bannertool/releases/download/1.2.3/bannertool-1.2.3-windows.zip", "d0f277bd875e2ad411844378155d27afe124780fcccbd81d9a594e886e2dd3c4")}
def run(*cmd): print(">", *cmd, flush=True); subprocess.run([str(c) for c in cmd], check=True, cwd=ROOT)
shutil.rmtree(W, ignore_errors=True); BIN.mkdir(parents=True)
for name, (url, sha) in GET.items():
    data = urllib.request.urlopen(url, timeout=60).read()
    assert hashlib.sha256(data).hexdigest() == sha, name
    z = zipfile.ZipFile(io.BytesIO(data)); print(name, z.namelist())
    for n in z.namelist():
        base = n.rsplit("/", 1)[-1].lower()
        if base == name + ".exe" or base.endswith(".dll"): (BIN / base).write_bytes(z.read(n))
        elif "license" in base: (BIN / f"{name}-{base}").write_bytes(z.read(n))
stub = ROOT / "build/gen/PC_TOOLS"; stub.mkdir(parents=True, exist_ok=True)
(stub / "stub.c").write_text(STUB)
run("cmake", "-S", ROOT, "-B", W / "pc", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_C_COMPILER=gcc", "-DCMAKE_CXX_COMPILER=g++", "-DGAME=PC_TOOLS", "-DGOW_WINDOW=OFF", "-DCMAKE_EXE_LINKER_FLAGS=-static")
run("cmake", "--build", W / "pc", "--target", "gow_disc", "at3_standalone", "movie_decode")
shutil.copy(W / "pc/gow_disc.exe", BIN); shutil.copy(W / "pc/movie_decode.exe", BIN / "decodifica.exe")  # (decodes the movies)
run("gcc", "-O3", "-static", "-o", BIN / "cine.exe", "tools/movie3ds/encode.c", "-lm")
at3 = next((W / "pc").rglob("libat3_standalone.a")); shim = [f"-I{ROOT / 'runtime'}", f"-I{ROOT / 'runtime/at3shim'}"]
deps = next(p for p in (ROOT / "build").rglob("at3_decoders.h")).parent
run("g++", "-O2", "-std=gnu++17", "-static", *shim, f"-I{deps}", f"-I{deps.parent}", "-o", BIN / "musica.exe", "tools/music3ds/convert.cpp", at3)
for f in subprocess.run(["git", "ls-files"], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines():
    if f.startswith(("docs/", ".git", "re/scripts/")): continue
    (REPO / f).parent.mkdir(parents=True, exist_ok=True); shutil.copy(ROOT / f, REPO / f)
icon = W / "app.ico"
run(sys.executable, "3ds/arte.py", "UCES01401", W)
from PIL import Image
Image.open(W / "icono.png").resize((256, 256), Image.NEAREST).save(icon)
with zipfile.ZipFile(W / "kit.zip", "w", zipfile.ZIP_STORED) as z:  # (the .exe compresses it; one file, because it is unpacked at every start)
    for p in sorted((ROOT / "build/kit").rglob("*")):
        if p.is_file(): z.write(p, p.relative_to(ROOT / "build/kit").as_posix())
hidden = "bisect collections dataclasses json math pathlib random re struct subprocess tempfile traceback wave zlib PIL.Image PIL.ImageDraw PIL.ImageFont PIL.PngImagePlugin".split()
run(sys.executable, "-m", "PyInstaller", "--noconfirm", "--onefile", "--windowed", "--name", "PSP-Recomp-3DS", "--icon", icon,
    "--python-option", "X utf8=1", "--distpath", ROOT / "dist", "--workpath", W / "pi", "--specpath", W,
    "--add-data", f"{REPO}{os.pathsep}repo", "--add-data", f"{W / 'kit.zip'}{os.pathsep}.", "--add-data", f"{BIN}{os.pathsep}bin", *[x for h in hidden for x in ("--hidden-import", h)], ROOT / "instalar.py")
exe = ROOT / "dist/PSP-Recomp-3DS.exe"; print(exe, exe.stat().st_size >> 20, "MB", hashlib.sha256(exe.read_bytes()).hexdigest())
