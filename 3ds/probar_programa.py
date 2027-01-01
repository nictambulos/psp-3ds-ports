"""probar_programa.py: builds the .3dsx and the .cia of a program with nothing of a game in it, to test the compiler and the tools."""
import os, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import instalar as I
if I.WIN:  # the .exe's tools, as it would use them
    I.FROZEN, I.PACK = True, I.ROOT / "build/exe"
gen = I.B / "gen/UCES01401_fast"; gen.mkdir(parents=True, exist_ok=True)
(gen / "stub.c").write_text('''#include "psp_rt.h"
const char *const RT_GAME_ID = "UCES01401", *const RT_MODULE_NAME = "";
const uint32_t RT_IMAGE_BASE = 0x08804000u, RT_IMAGE_SIZE = 0, RT_ENTRY = 0, RT_GP = 0, RT_TEXT_LO = 0x08804000u, RT_TEXT_HI = 0x08804000u;
const RtFuncEntry rt_funcs[] = {{0, 0}};
const size_t rt_funcs_count = 0;
''')
try: app, cia = I.program("UCES01401", I.check(), os.cpu_count() or 2)
except I.Problem as e: sys.exit(str(e))
data = app.read_bytes()
assert data[:4] == b"3DSX" and b"sdmc:/3ds/gow-psp/image.bin" in data and cia.stat().st_size > 100000, "bad paths or files"
print("ok", app, len(data), cia, cia.stat().st_size)
