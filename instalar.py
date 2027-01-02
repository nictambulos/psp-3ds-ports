#!/usr/bin/env python3
"""PSP Recomp 3DS: makes the 3DS version of a PSP game from YOUR OWN disc image.

    ./instalar.py                          opens a window
    ./instalar.py GAME.iso [OUTPUT]        without one; OUTPUT may be the SD card (default: salida/)
        --sin-cinematicas                  leaves the movies out (much quicker; the game skips them)
        --solo-programa                    only the .3dsx and the .cia (updating: the disc image and movies stay)
        --hilos N                          jobs at a time

Nothing of the game comes with this program: its code is translated from the disc image and compiled here, on this
computer, and what comes out is for your own console only. GPL-3.0, see LICENSE and CREDITS.md."""
import argparse, hashlib, json, os, queue, re, runpy, shutil, struct, subprocess, sys, tarfile, threading, traceback, urllib.request, zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

WIN, FROZEN = os.name == "nt", getattr(sys, "frozen", False)  # FROZEN: PSP-Recomp-3DS.exe (3ds/hacer_exe.py makes it)
MB = 1 << 20
if FROZEN:  # its sources go to a short path without spaces, and stay there so that the next time is quicker
    PACK = Path(sys._MEIPASS)
    ROOT = Path(os.environ.get("PSP3DS_DIR") or os.environ.get("SystemDrive", "C:") + "/psp-3ds-ports")
    PY = [sys.executable, "--run"]
else:
    ROOT = Path(__file__).resolve().parent
    PY = [sys.executable]
B = ROOT / "build"
KIT = ROOT / "kit"  # the .exe's: a C compiler for the 3DS and all that does not come from the game (3ds/hacer_kit.py, 3ds/hacer_gcc.sh)
CC = KIT / "bin/arm-none-eabi-gcc.exe"
GAMES = {
    "UCES01401": dict(name="God of War: Ghost of Sparta", short="Ghost of Sparta", dir="gow-psp", iso="ghost-of-sparta.iso",
                      code="CTR-H-GSPR", uid="0xF6A01", movies="/MOVIES/", tracks="0 4", eboot="f141fd1d4e71fb2ce9f9aa02ae6b88cf66c8c8136ecc401bc051a70fd70f2f09"),
    "ULES01372": dict(name="Metal Gear Solid: Peace Walker", short="Peace Walker", dir="pw-psp", iso="peace-walker.iso",
                      code="CTR-H-PWLK", uid="0xF6A02", movies="/mpg/", tracks="0", eboot="45289d0fadaa32f9b3927c4e4e51a760f010b3d59f31d02a4468fade0f2de8f3"),
}
# Peace Walker's own modules: where they sit in the game's memory, and files of C each becomes
MODULES = [("w00s01a", "PSP_GAME/USRDIR/prx/w00s01a.prx", "0x08DF3700", 16),
           ("sound3", "PSP_GAME/USRDIR/modules/sound3.prx", "0x08D95B00", 4),
           ("kjfs", "PSP_GAME/USRDIR/modules/kjfs.prx", "0x08DDD900", 2)]
TOOLS = {  # official releases, checked against these sums
    "makerom": ("https://github.com/3DSGuy/Project_CTR/releases/download/makerom-v0.19.0/makerom-v0.19.0-ubuntu_x86_64.zip",
                "287b809dec064e0ad597e3d272c49ecb7eed41693d5ee6fef9d8a8aa24c2497e"),
    "bannertool": ("https://github.com/carstene1ns/3ds-bannertool/releases/download/1.2.3/bannertool-1.2.3-linux.tar.gz",
                   "748519d200519db18e9fd00c332ac32f5411e41230258291e89953a76c1f7155"),
}

class Problem(Exception):
    pass

say = lambda text: print(text, flush=True)

def run(cmd, log, **kw):
    """Runs a step; its output goes to build/logs, and the end of it to the person when it fails."""
    path = B / "logs" / (log + ".txt"); path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        f.write((" ".join(map(str, cmd)) + "\n\n").encode()); f.flush()
        if WIN: kw.setdefault("creationflags", subprocess.CREATE_NO_WINDOW)
        code = subprocess.run([str(c) for c in cmd], stdout=f, stderr=subprocess.STDOUT, cwd=kw.pop("cwd", ROOT), **kw).returncode
    if code:
        tail = "\n".join(path.read_text(errors="replace").splitlines()[-15:])
        code &= 0xFFFFFFFF
        why = " (a Windows le falta un archivo que ese programa necesita)" if code == 0xC0000135 else ""
        with open(path, "a", encoding="utf-8") as f: f.write(f"\n[código de salida {code:X}{why}]\n")
        raise Problem(f"Ha fallado un paso ({log}), código {code:X}{why}. Registro completo: {path}\n\n{tail}")

# --- the disc image ---
def files_of(iso):
    """(path, first byte, size) of every file of an ISO 9660 image."""
    with open(iso, "rb") as f:
        f.seek(16 * 2048); d = f.read(2048)
        if d[1:6] != b"CD001": raise Problem("Eso no es una imagen ISO de PSP. Los .cso y .chd hay que pasarlos antes a .iso.")
        out, todo = [], [(struct.unpack_from("<I", d, 158)[0], struct.unpack_from("<I", d, 166)[0], "")]
        while todo:
            at, n, where = todo.pop()
            f.seek(at * 2048); d = f.read(n); i = 0
            while i < n:
                k = d[i]
                if not k: i = (i // 2048 + 1) * 2048; continue
                a, s = struct.unpack_from("<I", d, i + 2)[0], struct.unpack_from("<I", d, i + 10)[0]
                name = d[i + 33:i + 33 + d[i + 32]].decode("latin1").split(";")[0]
                if name not in ("\0", "\1"):
                    if d[i + 25] & 2: todo.append((a, s, where + name + "/"))
                    else: out.append((where + name, a * 2048, s))
                i += k
    return out

def read_file(iso, files, name):
    for p, at, n in files:
        if p.upper() == name.upper():
            with open(iso, "rb") as f: f.seek(at); return f.read(n)
    raise Problem(f"A la ISO le falta {name}.")

def identify(iso):
    files = files_of(iso)
    found = read_file(iso, files, "UMD_DATA.BIN").split(b"|")[0].decode("latin1").replace("-", "").strip()
    if found not in GAMES:
        raise Problem(f"Esta ISO es {found or 'desconocida'}. Solo valen:\n" + "\n".join(f"  {i}  {g['name']} (Europa)" for i, g in GAMES.items()))
    return found, files

# --- what has to be there ---
def unpack():
    """The .exe's sources, to ROOT. Files that are already the same keep their date: what was compiled is not repeated."""
    for src in (PACK / "repo").rglob("*"):
        dst = ROOT / src.relative_to(PACK / "repo")
        if src.is_dir(): dst.mkdir(parents=True, exist_ok=True); continue
        dst.parent.mkdir(parents=True, exist_ok=True); data = src.read_bytes()
        if not dst.exists() or dst.read_bytes() != data: dst.write_bytes(data)
    pack = PACK / "kit.zip"; stamp = hashlib.sha256(pack.read_bytes()).hexdigest(); done = KIT / "hecho.txt"
    if not done.exists() or done.read_text() != stamp:
        shutil.rmtree(KIT, ignore_errors=True)
        with zipfile.ZipFile(pack) as z: z.extractall(KIT)
        done.write_text(stamp)

def devkitpro():
    for d in (os.environ.get("DEVKITPRO"), "/opt/devkitpro", Path.home() / "devkitpro"):
        if d and (Path(d) / "devkitARM/bin/arm-none-eabi-gcc").exists(): return Path(d)
    raise Problem("Falta devkitPro. Instálalo siguiendo https://devkitpro.org/wiki/Getting_Started y luego:\n"
                  "  sudo dkp-pacman -S 3ds-dev 3ds-libpng 3ds-zlib")

def check():
    if FROZEN: return None  # (the compiler is inside)
    if WIN: raise Problem("En Windows usa PSP-Recomp-3DS.exe / On Windows use PSP-Recomp-3DS.exe:\nhttps://github.com/nictambulos/psp-3ds-ports/releases/latest")
    miss = [c for c in ("cmake", "ninja", "gcc", "g++") if not shutil.which(c)]
    if miss: raise Problem("Falta " + ", ".join(miss) + ". En Ubuntu o Debian:\n  sudo apt install build-essential cmake ninja-build python3-gi gir1.2-gtk-3.0 python3-pil fonts-urw-base35")
    try: import PIL  # noqa: F401
    except ImportError: raise Problem("Falta Pillow. En Ubuntu o Debian:\n  sudo apt install python3-pil")
    dkp = devkitpro()
    for f in ("tools/bin/picasso", "tools/bin/3dsxtool", "libctru/lib/libctru.a", "libctru/lib/libcitro3d.a",
              "portlibs/3ds/lib/libpng16.a", "portlibs/3ds/lib/libz.a", "cmake/3DS.cmake"):
        if not (dkp / f).exists(): raise Problem(f"A devkitPro le falta {f}:\n  sudo dkp-pacman -S 3ds-dev 3ds-libpng 3ds-zlib")
    return dkp

def tool(name):
    if FROZEN: return PACK / "bin" / (name + ".exe")
    exe = B / "herramientas" / name
    if exe.exists(): return exe
    url, sha = TOOLS[name]; pack = exe.parent / url.rsplit("/", 1)[1]
    exe.parent.mkdir(parents=True, exist_ok=True)
    say(f"Descargando {name}...")
    with urllib.request.urlopen(url, timeout=60) as r: data = r.read()
    if hashlib.sha256(data).hexdigest() != sha: raise Problem(f"La descarga de {name} no es la esperada; no se usa.")
    pack.write_bytes(data)
    if pack.suffix == ".zip":
        with zipfile.ZipFile(pack) as z: inside = z.read(next(n for n in z.namelist() if n.rsplit("/", 1)[-1] == name))
    else:
        with tarfile.open(pack) as t: inside = t.extractfile(next(m for m in t if m.isfile() and m.name.rsplit("/", 1)[-1] == name)).read()
    exe.write_bytes(inside); exe.chmod(0o755)
    return exe

# --- steps ---
STUB = ('#include "psp_rt.h"\n/* no game: only --movie-test is used */\n'
        'const char *const RT_GAME_ID = "", *const RT_MODULE_NAME = "";\n'
        'const uint32_t RT_IMAGE_BASE = 0x08804000u, RT_IMAGE_SIZE = 0, RT_ENTRY = 0, RT_GP = 0;\n'
        'const RtFuncEntry rt_funcs[] = {{0, 0}};\nconst size_t rt_funcs_count = 0;\n')
def pc_tools(jobs):
    """Programs for this computer: gow_disc (decrypts the game's main program) and the runtime, which decodes movies."""
    if FROZEN: return PACK / "bin"  # (made beforehand)
    d = B / "pc"; stub = B / "gen/PC_TOOLS"; stub.mkdir(parents=True, exist_ok=True)
    (stub / "stub.c").write_text(STUB)
    run(["cmake", "-S", ROOT, "-B", d, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DGAME=PC_TOOLS", "-DGOW_WINDOW=OFF"], "pc-configurar")
    run(["cmake", "--build", d, "-j", jobs], "pc-compilar")
    return d

def translate(game, iso, files, pc, jobs):
    gen = B / "gen" / (game + "_fast"); eboot = B / "eboot" / (game + "_EBOOT.BIN"); eboot.parent.mkdir(parents=True, exist_ok=True)
    run([pc / ("gow_disc" + ".exe" * WIN), "--disc", iso, "--decrypt-eboot", eboot], "descifrar")
    if hashlib.sha256(eboot.read_bytes()).hexdigest() != GAMES[game]["eboot"]:
        raise Problem("El programa de esta ISO no es el de la versión que conoce el port (ISO parcheada, traducida o dañada).")
    sources = [eboot, *sorted((ROOT / "recomp").rglob("*.py")), *sorted((ROOT / "recomp").rglob("*.json")), *sorted((ROOT / "recomp/pw").glob("*.*")), ROOT / "tools/recomp_prx.py"]
    stamp = hashlib.sha256(b"".join(hashlib.sha256(p.read_bytes()).digest() for p in sources)).hexdigest()
    if (gen / "hecho.txt").exists() and (gen / "hecho.txt").read_text() == stamp:
        say("  (ya estaba hecho)"); return gen
    shutil.rmtree(gen, ignore_errors=True)
    nids = ROOT / "re/out/psp_nids_ppsspp.tsv"
    run([*PY, ROOT / "recomp/recomp.py", "--elf", eboot, "--ghidra", ROOT / "re/out/recomp/UCUS98737_EBOOT.BIN.recomp.json",
         "--nids", nids, "--out", gen, "--difftest", 0, "--boot", 0, "--all", "--auto-analyze", "--fast",
         *(["--extra-funcs", ROOT / "recomp/pw/extra_funcs.txt"] if game == "ULES01372" else [])], "traducir")
    if game == "ULES01372":
        sys.path[:0] = [str(ROOT / "recomp"), str(ROOT / "recomp/pw")]
        import link_w00s01a, pspelf
        work = B / "modulos"; work.mkdir(exist_ok=True)
        def module(m):
            name, path, base, chunks = m
            prx = read_file(iso, files, path); (work / (name + ".prx")).write_bytes(prx)
            if name == "w00s01a": live = link_w00s01a.link(prx)
            else: mod = pspelf.PspModule.parse(prx); mod.load(int(base, 16)); live = bytes(mod.image)
            (work / (name + ".live")).write_bytes(live)
            run([*PY, ROOT / "tools/recomp_prx.py", "--elf", work / (name + ".prx"), "--live", work / (name + ".live"), "--base", base,
                 "--name", name, "--chunks", chunks, "--eboot-dir", gen, "--out", gen / ("prx_" + name)], "modulo-" + name)
        with ThreadPoolExecutor(min(jobs, 3)) as ex: list(ex.map(module, MODULES))
        run([*PY, ROOT / "recomp/vfpuspec.py", gen], "traducir-vfpu")
        run([*PY, ROOT / "recomp/pw/gen_patch.py"], "traducir-retoques")
        shutil.copy(ROOT / "recomp/pw/cold.txt", gen)
    (gen / "hecho.txt").write_text(stamp)
    return gen

def compile_with_kit(game, gen, d, jobs, step):
    """What devkitPro's tools do on Linux: compiles the game's code, and links it with the pieces that were made beforehand."""
    items = json.loads((KIT / game / "juego.json").read_text()); cold = set((gen / "cold.txt").read_text().split()) if (gen / "cold.txt").exists() else set()
    near = lambda p: os.path.relpath(p, ROOT).replace("\\", "/")  # (short, and without the letters of a folder's name that GCC may not take)
    include = ["-I" + near(p) for p in (ROOT / "runtime", gen, *(gen / ("prx_" + m[0]) for m in MODULES)) if p.exists()] + ["-isystem", near(KIT / "include")]
    made = d / "obj"; made.mkdir(parents=True, exist_ok=True); todo, link = [], []
    for i in items:
        if isinstance(i, str): link.append(i); continue
        if "kit" in i: link.append(near(KIT / i["kit"])); continue
        for src in ([ROOT / i["src"]] if "src" in i else sorted((gen / i["gen"]).glob("*.c"))):
            obj = made / (src.stem + ".o"); link.append(near(obj))
            todo.append((src, obj, [*i["flags"], *(["-Os"] if src.name in cold else []), *include]))
    common = b"".join(p.read_bytes() for p in [*sorted(gen.rglob("*.h")), *sorted(gen.rglob("*.inc")), *sorted((ROOT / "runtime").glob("*.h"))]) + (KIT / "hecho.txt").read_bytes()
    common = hashlib.sha256(common).digest(); done = [0]; lock = threading.Lock()
    def one(x):
        src, obj, flags = x; key = hashlib.sha256(common + repr(flags).encode() + src.read_bytes()).hexdigest(); mark = obj.with_suffix(".txt")
        if not (obj.exists() and mark.exists() and mark.read_text() == key):
            mark.unlink(missing_ok=True); run([CC, *flags, "-o", near(obj), "-c", near(src)], "3ds-" + src.stem); mark.write_text(key)
        with lock:
            done[0] += 1
            if done[0] % 20 == 0: step(f"  {done[0]} de {len(todo)}")
    with ThreadPoolExecutor(jobs) as ex:
        work = [ex.submit(one, x) for x in sorted(todo, key=lambda x: -x[0].stat().st_size)]
        try: [w.result() for w in work]
        except BaseException: ex.shutdown(cancel_futures=True); raise
    name = f"gow_rt_{game}_fast"; elf = d / (name + ".elf"); args = d / "enlazar.txt"
    args.write_text("\n".join('"' + x.replace('"', '\\"') + '"' for x in [*link, "-L" + near(KIT / "lib"), "-lm", "-lstdc++", "-lm", "-o", near(elf)]))
    run([CC, "@" + near(args)], "3ds-enlazar")
    sys.path.insert(0, str(ROOT / "3ds")); import elf3dsx
    (d / (name + ".3dsx")).write_bytes(elf3dsx.convert(elf.read_bytes(), (KIT / game / "icono.smdh").read_bytes()))

def program(game, gen, dkp, jobs, step=say):
    g = GAMES[game]; d = B / ("3ds_" + game)
    art = d / "arte"; art.mkdir(parents=True, exist_ok=True)
    run([*PY, ROOT / "3ds/arte.py", game, art], "dibujar-icono")
    if dkp:
        env = {**os.environ, "DEVKITPRO": str(dkp), "DEVKITARM": str(dkp / "devkitARM")}
        run(["cmake", "-S", ROOT, "-B", d, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DGOW_WINDOW=OFF", f"-DCMAKE_TOOLCHAIN_FILE={ROOT / 'cmake/3ds.cmake'}",
             f"-DGAME={game}_fast", f"-DGOW_SD_DIR=sdmc:/3ds/{g['dir']}", f"-DGOW_DISC_NAME={g['iso']}", f"-DGOW_COMPAT_ID={game}", f"-DGOW_GAME_NAME={g['name']}",
             f"-DGOW_ICON={art / 'icono.png'}"], "3ds-configurar", env=env)
        run(["cmake", "--build", d, "-j", jobs], "3ds-compilar", env=env)
    else: compile_with_kit(game, gen, d, jobs, step)
    name = d / f"gow_rt_{game}_fast"
    banner, icon = art / "banner.bnr", art / "icono.icn"
    bt = tool("bannertool")
    run([bt, "makebanner", "-i", art / "banner.png", "-a", art / "silencio.wav", "-o", banner], "cia-banner")
    run([bt, "makesmdh", "-s", g["short"], "-l", g["name"] + " (port no oficial)", "-p", "PSP Recomp 3DS", "-i", art / "icono.png", "-o", icon], "cia-icono")
    run([tool("makerom"), "-f", "cia", "-target", "t", "-exefslogo", "-o", str(name) + ".cia", "-elf", str(name) + ".elf", "-rsf", ROOT / "3ds/app.rsf",
         "-icon", icon, "-banner", banner, "-DAPP_TITLE=" + g["short"], "-DAPP_CODE=" + g["code"], "-DAPP_UID=" + g["uid"]], "cia")
    return Path(str(name) + ".3dsx"), Path(str(name) + ".cia")

def same(a, b):
    """Reads both back, past the cache of the written one where that can be done: bad cards lose what is written to them."""
    if a.stat().st_size != b.stat().st_size: return False
    with open(a, "rb") as x, open(b, "rb") as y:
        if hasattr(os, "posix_fadvise"): os.posix_fadvise(y.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        while True:
            p, q = x.read(4 * MB), y.read(4 * MB)
            if p != q: return False
            if not p: return True

def put(src, dst):
    dst.parent.mkdir(parents=True, exist_ok=True); part = dst.with_name(dst.name + ".parte")
    shutil.copyfile(src, part)
    with open(part, "r+b") as f: os.fsync(f.fileno())
    if not same(src, part):
        part.unlink(); raise Problem(f"{dst} no se ha escrito bien. Si es una tarjeta SD, puede estar dañada.")
    os.replace(part, dst)

def music(pc, iso, files):
    """Ghost of Sparta's stereo music, in the copy of the disc image: changed for packets that cost the 3DS far less."""
    conv = pc / "musica.exe"
    if not FROZEN:
        conv = B / "musica"; obj = next(pc.rglob("rt_at3dec.cpp.o"))
        run(["g++", "-O2", "-I", ROOT / "runtime", "-o", conv, ROOT / "tools/music3ds/convert.cpp", obj, next(pc.rglob("libat3_standalone.a")), "-lm"], "musica-compilar")
    todo = "".join(f"{at // 2048} {n}\n" for p, at, n in sorted(files) if p.upper().endswith(".AT3"))
    (B / "musica.txt").write_text(todo)
    with open(B / "musica.txt", "rb") as f: run([conv, iso], "musica-convertir", stdin=f)

def convert(rt, enc, pmf, tmp, made, tracks, log):
    """One movie: the sound of each language that it has, and then its pictures, straight from the decoder to the encoder."""
    sound = []
    for t in tracks.split():
        wav = tmp / (t + ".wav"); run([rt, "--movie-test", pmf, f"+{wav}", t], f"{log}-{t}")
        if wav.stat().st_size > 44: sound.append(f"{t}={wav}")
    path = B / "logs" / (log + "-imagen.txt"); quiet = {"creationflags": subprocess.CREATE_NO_WINDOW} if WIN else {}
    with open(path, "wb") as f:
        p = subprocess.Popen([str(rt), "--movie-test", str(pmf), "-"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=f, **quiet)
        try: run([enc, "-", tmp / made.name, 400, *sound], log, stdin=p.stdout)
        finally: p.stdout.close(); code = p.wait()
    if code: raise Problem(f"Ha fallado un paso ({log}), código {code & 0xFFFFFFFF:X}. Registro completo: {path}")
    os.replace(tmp / made.name, made)

def movies(game, iso, files, pc, out, jobs, step):
    g = GAMES[game]; enc = pc / "cine.exe" if FROZEN else B / "encode"; rt = pc / ("decodifica.exe" if FROZEN else "gow_rt_PC_TOOLS"); out.mkdir(parents=True, exist_ok=True); work = B / "cine" / game; work.mkdir(parents=True, exist_ok=True)
    if not FROZEN: run(["gcc", "-O3", "-march=native", "-o", enc, ROOT / "tools/movie3ds/encode.c", "-lm"], "cine-compilar")
    todo = {}
    for p, at, n in files:  # (the same movie may be there more than once: the name is what tells them apart)
        if not p.upper().endswith(".PMF") or g["movies"] not in p: continue
        with open(iso, "rb") as f: f.seek(at); h = f.read(96)
        if h[:4] == b"PSMF": todo.setdefault("%08X_%08X.gmv" % (int.from_bytes(h[12:16], "big"), int.from_bytes(h[0x5A:0x60], "big") & 0xFFFFFFFF), (p, at, n))
    done = [0]; lock = threading.Lock(); failed = []
    def one(item):
        name, (p, at, n) = item; made = work / name
        if not made.exists():
            pmf = work / (name + ".pmf"); tmp = work / (name + ".tmp"); tmp.mkdir(exist_ok=True)
            with open(iso, "rb") as f: f.seek(at); pmf.write_bytes(f.read(n))
            try: convert(rt, enc, pmf, tmp, made, g["tracks"], "cine-" + Path(p).stem)
            except Problem as e:
                with lock: failed.append(f"{p}: {e}")
            pmf.unlink(); shutil.rmtree(tmp, ignore_errors=True)
        if made.exists() and not ((out / name).exists() and same(made, out / name)): put(made, out / name)
        with lock: done[0] += 1; step(f"  cinemática {done[0]} de {len(todo)}")
    with ThreadPoolExecutor(jobs) as ex: list(ex.map(one, sorted(todo.items(), key=lambda x: -x[1][2])))
    font = next((f for f in (KIT / "fuentes/P052-Bold.otf", "/usr/share/fonts/opentype/urw-base35/P052-Bold.otf", "/usr/share/fonts/urw-base35/P052-Bold.otf") if Path(f).exists()), None)
    if game == "UCES01401" and font:
        run([*PY, ROOT / "tools/movie3ds/subs.py", iso, work, font], "cine-subtitulos"); put(work / "subs.bin", out / "subs.bin")
    if failed: say(f"  {len(failed)} cinemáticas no se han podido convertir; el juego las saltará. Registros en {B / 'logs'}")

def install(iso, out, with_movies=True, only_program=False, jobs=None, step=say):
    iso, out = Path(iso).expanduser().resolve(), Path(out).expanduser().resolve()
    jobs = jobs or max(1, min(os.cpu_count() or 1, 8))
    if FROZEN: unpack()
    if not iso.is_file(): raise Problem(f"No encuentro {iso}")
    game, files = identify(iso); dkp = check(); g = GAMES[game]; dst = out / "3ds" / g["dir"]
    step(f"{g['name']} ({game})")
    out.mkdir(parents=True, exist_ok=True)
    disc = dst / g["iso"]; need = 0 if only_program or (disc.exists() and disc.stat().st_size == iso.stat().st_size) else iso.stat().st_size
    if shutil.disk_usage(out).free < need + (700 if with_movies and not only_program else 60) * MB: raise Problem(f"No hay sitio en {out}: hacen falta unos {need // MB + 700} MB.")
    step("1/6 Herramientas para este equipo (la primera vez descarga código libre)"); pc = pc_tools(jobs)
    step("2/6 Traduciendo el juego desde tu ISO (un par de minutos)"); gen = translate(game, iso, files, pc, jobs)
    step("3/6 Compilando para la 3DS (varios minutos)"); app, cia = program(game, gen, dkp, jobs, step)
    step("4/6 Copiando el programa"); put(app, dst / (g["dir"] + ".3dsx")); put(gen / "image.bin", dst / "image.bin"); put(cia, out / "cias" / (g["dir"] + ".cia"))
    (dst / "ms0/PSP/SAVEDATA").mkdir(parents=True, exist_ok=True); (dst / "videos").mkdir(exist_ok=True)
    if only_program: step("5/6 y 6/6 no hacen falta"); return dst
    step("5/6 Copiando la ISO")
    if need:
        if game == "UCES01401":
            tmp = B / "iso-con-musica.iso"; shutil.copyfile(iso, tmp)
            try: step("  adaptando la música"); music(pc, tmp, files); put(tmp, disc)
            finally: tmp.unlink(missing_ok=True)
        else: put(iso, disc)
    else: step("  (ya estaba)")
    if with_movies: step("6/6 Convirtiendo las cinemáticas (puede tardar bastante)"); movies(game, iso, files, pc, dst / "videos", jobs, step)
    else: step("6/6 Sin cinemáticas: el juego las saltará")
    return dst

def finished(out):
    return (f"Listo en {out}\n\n- Copia la carpeta 3ds a la raíz de la tarjeta SD (si no la has elegido directamente).\n"
            "- Abre el juego desde el Homebrew Launcher, o instala con FBI el archivo de la carpeta cias.\n"
            "- El sonido necesita haber pasado DSP1 una vez en la consola.\n- No compartas estos archivos: contienen el juego.")

CSS = """
window { background: #10141c; color: #f1f5f9; } label { color: #f1f5f9; } .suave { color: #94a3b8; font-size: 12px; } .titulo { font-size: 24px; font-weight: bold; }
.crear { background: #2563eb; color: white; font-weight: bold; padding: 8px 32px; border: none; } .crear:disabled { background: #334155; color: #94a3b8; }
textview, textview text { background: #1c2330; color: #e2e8f0; font-family: monospace; font-size: 12px; } checkbutton label { color: #f1f5f9; }
filechooserbutton button, filechooserbutton combobox button { background: #1c2330; border: 1px solid #334155; box-shadow: none; } filechooserbutton image { color: #94a3b8; } filechooserbutton label, filechooserbutton cellview { color: #f1f5f9; text-shadow: none; }
progressbar trough { min-height: 6px; } progressbar progress { min-height: 6px; background: #2563eb; }"""

def window():
    import gi
    gi.require_version("Gtk", "3.0"); gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GLib, Gtk
    look = Gtk.CssProvider(); look.load_from_data(CSS.encode())
    Gtk.StyleContext.add_provider_for_screen(Gdk.Screen.get_default(), look, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    w = Gtk.Window(title="PSP Recomp 3DS", default_width=700, default_height=600, border_width=20)
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8); w.add(box)
    def label(text, cls=None):
        l = Gtk.Label(label=text, xalign=0, wrap=True); cls and l.get_style_context().add_class(cls); box.pack_start(l, False, False, 0)
    label("PSP Recomp 3DS", "titulo")
    label("God of War: Ghost of Sparta (UCES01401). Peace Walker (ULES01372) también, pero está mucho más verde.\nProbado solo en Old 3DS. Usa tu propia ISO.", "suave")
    label("1. Tu ISO")
    iso = Gtk.FileChooserButton(title="Elige tu ISO", action=Gtk.FileChooserAction.OPEN); box.pack_start(iso, False, False, 0)
    kinds = Gtk.FileFilter(); kinds.set_name("ISO de PSP"); kinds.add_pattern("*.iso"); kinds.add_pattern("*.ISO"); iso.add_filter(kinds)
    label("2. La tarjeta SD, o una carpeta")
    out = Gtk.FileChooserButton(title="Elige la tarjeta SD o una carpeta", action=Gtk.FileChooserAction.SELECT_FOLDER); box.pack_start(out, False, False, 0)
    (ROOT / "salida").mkdir(exist_ok=True); out.set_filename(str(ROOT / "salida"))
    mov = Gtk.CheckButton(label="Convertir las cinemáticas (tarda bastante)", active=True); only = Gtk.CheckButton(label="Solo actualizar el programa (ya lo tengo instalado)")
    for c in (mov, only): box.pack_start(c, False, False, 0)
    only.connect("toggled", lambda c: mov.set_sensitive(not c.get_active()))
    go = Gtk.Button(label="Crear", halign=Gtk.Align.CENTER); go.get_style_context().add_class("crear"); box.pack_start(go, False, False, 6)
    bar = Gtk.ProgressBar(); box.pack_start(bar, False, False, 0)
    text = Gtk.TextView(editable=False, cursor_visible=False, wrap_mode=Gtk.WrapMode.WORD_CHAR, left_margin=10, top_margin=8); scroll = Gtk.ScrolledWindow(); scroll.add(text); box.pack_start(scroll, True, True, 0)
    def add(t):
        buf = text.get_buffer(); buf.insert(buf.get_end_iter(), t + "\n"); text.scroll_to_iter(buf.get_end_iter(), 0, False, 0, 0)
        m = re.match(r"(\d)/6", t)
        if m: bar.set_fraction((int(m[1]) - 1) / 6)
    def show(t): GLib.idle_add(add, t)
    def end(t, bad):
        go.set_sensitive(True); bar.set_fraction(0 if bad else 1); add("\n" + t)
        d = Gtk.MessageDialog(transient_for=w, modal=True, message_type=Gtk.MessageType.ERROR if bad else Gtk.MessageType.INFO, buttons=Gtk.ButtonsType.OK, text="No se ha podido terminar" if bad else "Listo", secondary_text=t)
        d.connect("response", lambda d, r: d.destroy()); d.show_all()
    def work(a):
        global say
        say = show
        try: install(*a, step=show); t, bad = finished(a[1]), False
        except Problem as e: t, bad = str(e), True
        except Exception as e: t, bad = f"{type(e).__name__}: {e}", True
        GLib.idle_add(end, t, bad)
    def start(_):
        if not iso.get_filename(): return end("Elige primero tu ISO.", True)
        go.set_sensitive(False)
        threading.Thread(target=work, args=((iso.get_filename(), out.get_filename(), mov.get_active(), only.get_active()),), daemon=True).start()
    go.connect("clicked", start); w.connect("destroy", Gtk.main_quit); w.show_all()
    w.parts = iso, out, mov, only, go, text
    return w, Gtk

def window_windows():
    import tkinter as tk
    from tkinter import filedialog, messagebox, scrolledtext
    dark, card, ink, soft = "#10141c", "#1c2330", "#f1f5f9", "#94a3b8"
    w = tk.Tk(); w.title("PSP Recomp 3DS"); w.configure(bg=dark, padx=20, pady=16); w.columnconfigure(0, weight=1); w.rowconfigure(10, weight=1)
    iso, out, only, mov = tk.StringVar(), tk.StringVar(value=str(Path.home() / "Desktop/PSP Recomp 3DS")), tk.BooleanVar(), tk.BooleanVar(value=True)
    def label(row, text, size=10, color=ink, bold=False):
        tk.Label(w, text=text, font=("Segoe UI", size, "bold" if bold else "normal"), bg=dark, fg=color, justify="left").grid(row=row, column=0, columnspan=2, sticky="w", pady=(6, 2))
    def pick(row, var, choose):
        tk.Entry(w, textvariable=var, bg=card, fg=ink, insertbackground=ink, relief="flat", font=("Segoe UI", 10)).grid(row=row, column=0, sticky="we", ipady=6)
        tk.Button(w, text="Elegir / Browse", command=lambda: var.set(choose() or var.get()), relief="flat", bg="#334155", fg=ink, padx=10).grid(row=row, column=1, padx=(8, 0), sticky="ns")
    label(0, "PSP Recomp 3DS", 18, bold=True)
    label(1, "God of War: Ghost of Sparta (UCES01401). Peace Walker (ULES01372) también, pero está mucho más verde.\nProbado solo en Old 3DS / Tested only on Old 3DS. Usa tu propia ISO / Use your own ISO.", 9, soft)
    label(2, "1. Tu ISO / Your ISO"); pick(3, iso, lambda: filedialog.askopenfilename(filetypes=[("PSP ISO", "*.iso")]))
    label(4, "2. Tarjeta SD o carpeta / SD card or folder"); pick(5, out, filedialog.askdirectory)
    for row, text, var in ((6, "Poner las cinemáticas (tarda más) / Include the movies (takes longer)", mov), (7, "Solo actualizar el programa / Only update the program", only)):
        tk.Checkbutton(w, text=text, variable=var, bg=dark, fg=ink, selectcolor=card, activebackground=dark, activeforeground=ink, font=("Segoe UI", 10)).grid(row=row, column=0, sticky="w", pady=6)
    log = scrolledtext.ScrolledText(w, height=12, width=84, bg=card, fg="#e2e8f0", relief="flat", font=("Consolas", 9), state="disabled"); log.grid(row=10, column=0, columnspan=2, sticky="nsew", pady=(10, 0))
    todo = queue.Queue()
    def work(a):
        global say
        say = todo.put
        try: install(*a, step=say); t, bad = finished(a[1]), False
        except Problem as e: t, bad = str(e), True
        except Exception as e: t, bad = f"{type(e).__name__}: {e}", True
        todo.put((t, bad))
    def look():  # (only this thread may touch the window)
        while not todo.empty():
            t = todo.get(); end = isinstance(t, tuple)
            log.configure(state="normal"); log.insert("end", ("\n" + t[0] if end else t) + "\n"); log.see("end"); log.configure(state="disabled")
            if end:
                go.configure(state="normal"); (messagebox.showerror if t[1] else messagebox.showinfo)("PSP Recomp 3DS", t[0])
        w.after(150, look)
    def start():
        if not iso.get(): return messagebox.showerror("PSP Recomp 3DS", "Elige primero tu ISO. / Pick your ISO first.")
        go.configure(state="disabled"); threading.Thread(target=work, args=((iso.get(), out.get(), mov.get(), only.get()),), daemon=True).start()
    go = tk.Button(w, text="Crear / Build", command=start, relief="flat", bg="#2563eb", fg="white", font=("Segoe UI", 12, "bold"), padx=28, pady=6); go.grid(row=8, column=0, columnspan=2)
    look(); w.parts = iso, out, only, mov, go, log
    return w

def main():
    for name in ("stdout", "stderr"):  # (a Windows program without a console has none, unless they go to a file)
        if getattr(sys, name) is None: setattr(sys, name, open(os.devnull, "w"))
    if FROZEN and sys.argv[1:2] == ["--run"]:  # a step of the translation, in its own process
        sys.argv = sys.argv[2:]; sys.path.insert(0, str(Path(sys.argv[0]).parent))
        try: runpy.run_path(sys.argv[0], run_name="__main__"); return 0
        except SystemExit as e:
            if isinstance(e.code, str): print(e.code)
            return e.code if isinstance(e.code, int) else int(e.code is not None)
        except Exception: traceback.print_exc(file=sys.stdout); return 1
    if WIN and not FROZEN:
        print("En Windows usa PSP-Recomp-3DS.exe: esta en Releases, en la pagina del proyecto. / On Windows use PSP-Recomp-3DS.exe, from the project's Releases page.")
        if len(sys.argv) == 1: input("Enter...")
        return 1
    if len(sys.argv) == 1 and WIN: window_windows().mainloop(); return 0
    if len(sys.argv) == 1:
        try: _, gtk = window()
        except (ImportError, ValueError, AttributeError, TypeError): print("No se puede abrir la ventana (python3-gi y gir1.2-gtk-3.0). Sin ella: ./instalar.py JUEGO.iso [SALIDA]"); return 1
        gtk.main(); return 0
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iso"); ap.add_argument("salida", nargs="?", default=str(ROOT / "salida"))
    ap.add_argument("--sin-cinematicas", action="store_true"); ap.add_argument("--solo-programa", action="store_true"); ap.add_argument("--hilos", type=int)
    a = ap.parse_args()
    try: install(a.iso, a.salida, not a.sin_cinematicas, a.solo_programa, a.hilos)
    except Problem as e: print("\n" + str(e), file=sys.stderr); return 1
    print("\n" + finished(a.salida)); return 0

if __name__ == "__main__":
    sys.exit(main())
