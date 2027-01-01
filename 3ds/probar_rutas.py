"""probar_rutas.py (Windows, in .github/workflows/exe.yml): do folders and definitions reach a Windows compiler as written when CMake
comes from MSYS2, as devkitPro's does? devkitPro itself cannot be downloaded there, so another compiler stands in."""
import subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import instalar as I
dkp, gcc = Path(sys.argv[1]), I.msys(sys.argv[2])
src = Path("C:/prueba-rutas"); (src / "inc").mkdir(parents=True, exist_ok=True)
(src / "inc/a.h").write_text("#define A 7\n"); (src / "m.c").write_text('#include <stdio.h>\n#include "a.h"\nint main(void) { puts(RT_SD_DIR "/image.bin"); puts(RT_GAME_NAME); return A - 7; }\n')
(src / "CMakeLists.txt").write_text('''cmake_minimum_required(VERSION 3.20)
project(p C)
add_executable(m m.c)
target_include_directories(m PRIVATE "${CMAKE_SOURCE_DIR}/inc")
target_compile_definitions(m PRIVATE RT_SD_DIR="${GOW_SD_DIR}" RT_GAME_NAME="${GOW_GAME_NAME}")
target_link_options(m PRIVATE "-Wl,-T,${CMAKE_SOURCE_DIR}/none.ld")
''')
(src / "none.ld").write_text("INSERT AFTER .data;\n")
def call(*c):
    r = subprocess.run([str(x) for x in c], env=I.unix_env(dkp), capture_output=True, text=True); print(">", *c); print(r.stdout[-3000:], r.stderr[-3000:], flush=True); assert not r.returncode
cmake = dkp / "msys2/usr/bin/cmake.exe"
call(cmake, "-S", I.msys(src), "-B", I.msys(src / "b"), "-G", "Unix Makefiles", "-DCMAKE_MAKE_PROGRAM=/usr/bin/make", "-DCMAKE_SYSTEM_NAME=Generic", "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY",
     "-DCMAKE_C_COMPILER=" + gcc, "-DGOW_SD_DIR=sdmc:/3ds/gow-psp", "-DGOW_GAME_NAME=God of War: Ghost of Sparta")
call(cmake, "--build", I.msys(src / "b"), "-j", 2, "--verbose")
exe = next(p for p in (src / "b").iterdir() if p.stem == "m" and p.is_file())
out = subprocess.run([str(exe)], capture_output=True, text=True).stdout.split("\n"); print(out)
assert out[:2] == ["sdmc:/3ds/gow-psp/image.bin", "God of War: Ghost of Sparta"]
