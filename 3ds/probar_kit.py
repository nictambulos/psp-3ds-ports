"""probar_kit.py: PSP-Recomp-3DS.exe's compiler and precompiled pieces make the .3dsx and the .cia of a program with no game in it (Windows)."""
import os, sys, zipfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import instalar as I
I.FROZEN, I.PACK = True, I.ROOT / "build/exe"  # the .exe's tools, as it would use them
I.KIT = I.ROOT / "build/kit"; I.CC = I.KIT / "bin/arm-none-eabi-gcc.exe"; (I.KIT / "hecho.txt").write_text("test")
gen = I.B / "gen/UCES01401_fast"; gen.mkdir(parents=True, exist_ok=True)
(gen / "stub.c").write_text('''#include "psp_rt.h"
const char *const RT_GAME_ID = "UCES01401", *const RT_MODULE_NAME = "";
const uint32_t RT_IMAGE_BASE = 0x08804000u, RT_IMAGE_SIZE = 0, RT_ENTRY = 0, RT_GP = 0, RT_TEXT_LO = 0x08804000u, RT_TEXT_HI = 0x08804000u;
const RtFuncEntry rt_funcs[] = {{0, 0}};
const size_t rt_funcs_count = 0;
''')
try: app, cia = I.program("UCES01401", gen, None, os.cpu_count() or 2)
except I.Problem as e: sys.exit(str(e))
data = app.read_bytes()
assert data[:4] == b"3DSX" and b"sdmc:/3ds/gow-psp/image.bin" in data and cia.stat().st_size > 100000, "bad paths or files"
print("ok", app, len(data), cia, cia.stat().st_size)
