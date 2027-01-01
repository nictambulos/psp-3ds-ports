"""Windows, in .github/workflows/exe.yml: devkitPro's installer is downloaded, opened, seen running, and waited for."""
import ctypes, subprocess, sys, threading, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import instalar as I
asked = []
ctypes.windll.user32.MessageBoxW = lambda *a: asked.append(a[1]) or 1
seen = []
def close():  # the person who cancels it
    for _ in range(60):
        time.sleep(1)
        if I.setup_running():
            seen.append(1); time.sleep(5)
            subprocess.run(["taskkill", "/f", "/im", "devkitProUpdater-3.0.3.exe"]); return
threading.Thread(target=close, daemon=True).start()
I.find_devkitpro = lambda: None
t = time.time()
try: I.devkitpro_windows(print); sys.exit("it should have said that it is missing")
except I.Problem as e: print(e)
print("asked", len(asked), "seen", len(seen), "%d s" % (time.time() - t)); assert asked and seen
