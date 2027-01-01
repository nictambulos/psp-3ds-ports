"""hacer_kit.py OUT: everything of the 3DS programs that does not come from a game, compiled beforehand with devkitPro, on Linux.
With it and a C compiler (3ds/hacer_gcc.sh), PSP-Recomp-3DS.exe only has to compile what it translates from the person's disc image.
No game takes part: where a game's code would go there is an empty file, and what is made from it is left out."""
import json, os, shlex, shutil, subprocess, sys, threading, urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import instalar as I

OUT = Path(sys.argv[1]).resolve(); DKP = I.devkitpro(); ARM = DKP / "devkitARM"; W = I.B / "kit-obra"
NEEDS_GAME = {"ULES01372": ("rt_fast", "rt_vfpu")}  # these read something made from the game: compiled with it
PREBUILT = ".o", ".obj"
env = {**os.environ, "DEVKITPRO": str(DKP), "DEVKITARM": str(ARM)}
def call(*c, **kw): return subprocess.run([str(x) for x in c], check=True, env=env, **kw)
def clean(src, dst):  # (without debugging data, which only makes it bigger and names folders of whoever builds it)
    dst.parent.mkdir(parents=True, exist_ok=True); call(ARM / "bin/arm-none-eabi-objcopy", "--strip-debug", src, dst)
shutil.rmtree(OUT, ignore_errors=True)
ver = subprocess.run([ARM / "bin/arm-none-eabi-gcc", "-dumpfullversion"], capture_output=True, text=True).stdout.strip(); print("GCC", ver)

one_at_a_time = threading.Lock()
def pieces(game, g):
    gen = W / "gen" / (game + "_fast"); mods = [m[0] for m in I.MODULES] if game == "ULES01372" else []
    gen.mkdir(parents=True, exist_ok=True); (gen / "stub.c").write_text("")
    for m in mods: (gen / ("prx_" + m)).mkdir(exist_ok=True); (gen / ("prx_" + m) / f"prx_{m}_table.c").write_text("")
    art = W / game / "arte"; art.mkdir(parents=True, exist_ok=True); call(sys.executable, I.ROOT / "3ds/arte.py", game, art)
    d = W / game / "b"
    with one_at_a_time:  # (both download the same libraries to the same folder)
        conf = subprocess.run(["cmake", "-S", I.ROOT, "-B", d, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DGOW_WINDOW=OFF", f"-DCMAKE_TOOLCHAIN_FILE={I.ROOT / 'cmake/3ds.cmake'}",
             f"-DGAME={game}_fast", f"-DGEN_ROOT={W / 'gen'}", f"-DGOW_SD_DIR=sdmc:/3ds/{g['dir']}", f"-DGOW_DISC_NAME={g['iso']}", f"-DGOW_COMPAT_ID={game}",
             f"-DGOW_GAME_NAME={g['name']}", f"-DGOW_ICON={art / 'icono.png'}"], capture_output=True, text=True)
    if conf.returncode: sys.exit("cmake failed:\n" + "\n".join((conf.stdout + conf.stderr).splitlines()[-60:]))
    elf = f"gow_rt_{game}_fast.elf"
    cmds = subprocess.run(["ninja", "-C", d, "-t", "commands", elf], check=True, capture_output=True, text=True).stdout.splitlines()
    link = shlex.split(cmds[-1].split("&&")[1])
    made = {}  # object: (source, options)
    for c in cmds:
        p = shlex.split(c)
        if "-c" not in p or "-o" not in p: continue
        opt, skip = [], False
        for x in p[1:]:
            if skip: skip = False; continue
            if x in ("-MT", "-MF", "-o", "-isystem", "-c", "-I"): skip = True; continue
            if x in ("-MD", "-g") or x.startswith("-I"): continue
            opt.append(x)
        made[p[p.index("-o") + 1]] = (Path(p[p.index("-c") + 1]), opt)
    items, files, here = [], [], OUT / game
    for x in link[1:]:
        if x in ("-o", elf, "-lm") or x.startswith("-L"): continue  # (g++ moves -lm to the end; the installer does too)
        x = x.replace(str(I.ROOT) + "/", "")
        if x.endswith(PREBUILT):
            src, opt = made[x]
            if src.is_relative_to(gen): items.append({"gen": src.relative_to(gen).parent.as_posix(), "flags": opt}); continue
            if src.stem in NEEDS_GAME.get(game, ()): items.append({"src": src.relative_to(I.ROOT).as_posix(), "flags": opt}); continue
            files.append(x); name = Path(x).name; items.append({"kit": f"{game}/{name}"})
        elif x.endswith(".a"):
            if not x.startswith("/"): files.append(x)
            items.append({"kit": ("lib/" if x.startswith("/") else game + "/") + Path(x).name})
        else: items.append(x)
    names = [i["kit"] for i in items if isinstance(i, dict) and "kit" in i]; assert len(names) - len(set(names)) <= 1, names
    call("ninja", "-C", d, *files, stdout=subprocess.DEVNULL)
    for x in files: clean(d / x, here / Path(x).name)
    for x in items:
        if isinstance(x, dict) and x.get("kit", "").startswith("lib/"):
            n = Path(x["kit"]).name; clean(next(p for p in (DKP / "portlibs/3ds/lib" / n, DKP / "libctru/lib" / n) if p.exists()), OUT / "lib" / n)
    call(DKP / "tools/bin/smdhtool", "--create", g["name"], f"{game} - port no oficial", "PSP Recomp 3DS", art / "icono.png", here / "icono.smdh")
    (here / "juego.json").write_text(json.dumps(items, indent=0))
    print(game, len(files), "pieces,", sum(1 for i in items if isinstance(i, dict) and "kit" not in i), "from the game")
with ThreadPoolExecutor() as ex: list(ex.map(lambda x: pieces(*x), I.GAMES.items()))
for n in ("libctru.a", "libcitro3d.a"): clean(DKP / "libctru/lib" / n, OUT / "lib" / n)

# the C library and the start-up code, for the one kind of ARM the 3DS has
T = "arm-none-eabi"; kind = "armv6k/fpu"; lib, gcc = ARM / T / "lib", ARM / "lib/gcc" / T / ver
for n in ("3dsx.specs", "3dsx.ld"): (OUT / T / "lib" / n).parent.mkdir(parents=True, exist_ok=True); shutil.copy(lib / n, OUT / T / "lib" / n)
for n in ("libc.a", "libg.a", "libm.a", "libstdc++.a", "libsysbase.a", "libpthread.a", "3dsx_crt0.o"):
    if (lib / kind / n).exists(): clean(lib / kind / n, OUT / T / "lib" / kind / n)
for p in (gcc / kind).iterdir():
    q = OUT / "lib/gcc" / T / ver / kind / p.name
    if p.suffix in (".o", ".a"): clean(p, q)
    elif p.suffix == ".specs": q.parent.mkdir(parents=True, exist_ok=True); shutil.copy(p, q); shutil.copy(p, OUT / "lib/gcc" / T / ver)
shutil.copytree(ARM / T / "include", OUT / T / "include", ignore=shutil.ignore_patterns("c++"))
shutil.copytree(DKP / "libctru/include", OUT / "include")

# the licences of what goes in it (the compiler's are added by hacer_gcc.sh; this repo's, and how to get every source, are in CREDITS.md)
L = OUT / "licencias"; L.mkdir(); raw = "https://raw.githubusercontent.com/"
for n, u in {"newlib": "mirror/newlib-cygwin/1b7c72fdcc4bde7520407d2d3364146f04fb8312/COPYING.NEWLIB", "libctru": "devkitPro/libctru/b6a148795aa173d5708ddf8352bc6411c1671fad/README.md", "citro3d": "devkitPro/citro3d/9f21cf7b380ce6f9e01a0420f19f0763e5443ca7/LICENSE"}.items():
    with urllib.request.urlopen(raw + u, timeout=60) as r: (L / (n + ".txt")).write_bytes(r.read())
for n in ("libpng", "zlib"): shutil.copy(DKP / f"portlibs/3ds/licenses/3ds-{n}/LICENSE", L / (n + ".txt"))
deps = I.B / "deps"; shutil.copy(deps / "openh264/LICENSE", L / "openh264.txt")
for p in deps.glob("libchdr-*/**/LICENSE*"): shutil.copy(p, L / ("libchdr-" + p.parent.name.split("-")[0] + ".txt"))
print(sorted(p.name for p in L.iterdir()))
