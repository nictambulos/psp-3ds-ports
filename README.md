# PSP Recomp 3DS · God of War: Ghost of Sparta y Peace Walker en una Old 3DS

**Ports no oficiales, hechos con IA (Claude, con Claude Code).** No es un emulador al uso: el código de cada juego de PSP
se traduce a C y se compila para la 3DS, y un entorno propio hace de PSP (gráficos, sonido, voces, guardado).

![God of War: Ghost of Sparta](docs/fotos/gow.png)

> ### ⚠️ Probado SOLO en una Old 3DS
> Nada de esto se ha probado en New 3DS, New 2DS, 2DS ni en los modelos XL. Puede funcionar, pero nadie lo ha comprobado.

> ### 🟢 Peace Walker está MUCHO más verde que God of War
> God of War se juega. *Metal Gear Solid: Peace Walker* es una prueba temprana: solo se ha probado la zona del tutorial. No
> esperes pasártelo.

**Aquí no hay ningún juego.** Ni ISO, ni código, ni archivos de los juegos, ni `.3dsx`/`.cia` ya hechos. El instalador lo
fabrica todo en tu ordenador a partir de **tu propia ISO**.

[Instalar](#instalar) · [Estado](#estado-real) · [Controles](#controles) · [Cómo funciona](#cómo-funciona) · [Hecho con IA](#hecho-con-ia) · [Créditos](#créditos) · [Legal](#legal) · [English](#english)

## Estado real

| | God of War: Ghost of Sparta | Metal Gear Solid: Peace Walker |
|---|---|---|
| Versión que hace falta | Europa, **UCES01401** | Europa, **ULES01372** |
| ¿Cómo va? | **Jugable, en beta** | **Muy verde**, solo para curiosear |
| Velocidad medida en Old 3DS | 22 a 30 fps según la escena | 19 a 20 fps en el tutorial (tope puesto en 20) |
| Probado en consola | Inicio del juego, peleas, guardar y cargar | Solo el tutorial, unos 14 minutos seguidos |
| Cinemáticas | Sí, con subtítulos | Convertidas por el instalador, poco probadas |

Lo que **falla o no está comprobado**:

- Ningún juego se ha terminado en la consola. Habrá cuelgues más adelante: guarda seguido.
- En God of War el stick puede gastar magia solo en algún momento.
- God of War se ha cerrado en las peleas en dos Old 3DS, la última vez con la v0.2. La v0.3 lleva una protección más amplia, **sin
  probar todavía en una consola**, y **el origen no se conoce**: en el emulador no ocurre. Si se cierra, manda el archivo
  `log.txt` de la carpeta del juego en la SD: ahora dice por qué.
- Salir con HOME se quedaba colgado. Hay un arreglo, **todavía sin confirmar en la consola**.
- El `.cia` arranca en una Old 3DS real (God of War, por el aviso de arriba), pero está menos probado que el `.3dsx`: si dudas, usa ese.
- En una **Old 2DS** la pantalla de abajo no se apaga, porque comparte la luz con la de arriba. Hecho sin tener una: sin probar.
- Hay recortes gráficos hechos a propósito (menos resolución interna y menos detalle a lo lejos) para llegar a esa velocidad.
- La pantalla de abajo queda en negro con la luz apagada, también a propósito: ahorra trabajo y batería.

## Fotos

Capturas de la imagen que dibuja el port, hechas en el emulador Azahar (no son fotos de la consola).

### God of War: Ghost of Sparta

| | |
|---|---|
| ![Menú](docs/fotos/gow-menu.png) | ![Escena inicial](docs/fotos/gow-escena.png) |
| ![Kratos](docs/fotos/gow-kratos.png) | ![Ataque](docs/fotos/gow-golpe.png) |
| ![Pelea](docs/fotos/gow-pelea.png) | |

### Metal Gear Solid: Peace Walker (mucho más verde)

| | |
|---|---|
| ![Tutorial en la playa](docs/fotos/pw-playa.png) | ![Agacharse](docs/fotos/pw-agacharse.png) |
| ![Diálogo](docs/fotos/pw-dialogo.png) | ![Control libre](docs/fotos/pw-control.png) |

## Instalar

**Necesitas:** una Old 3DS con [Luma3DS](https://github.com/LumaTeam/Luma3DS) y el Homebrew Launcher, haber pasado
[DSP1](https://github.com/zoogie/DSP1) una vez (para el sonido), la ISO de **tu** juego y un PC con Linux o Windows.

### En Windows (experimental)

1. Baja **[PSP-Recomp-3DS.exe](https://github.com/nictambulos/psp-3ds-ports/releases/latest/download/PSP-Recomp-3DS.exe)** y ábrelo.
   Lleva todo dentro: no hay que instalar Python, Ubuntu ni devkitPro.
2. Elige tu ISO y una carpeta, y pulsa **Crear**.
3. Copia la carpeta `3ds` a la raíz de la SD.

- Traduce y compila el juego en tu PC con un compilador propio. Tarda varios minutos.
- También convierte las cinemáticas, con subtítulos en God of War. Es lo que más tarda: puedes quitar la casilla y el juego las salta.
  Si instalaste una versión que no las ponía, crea el juego otra vez en la misma carpeta y copia `videos/` a la SD.
- El programa no está firmado, así que Windows puede avisar. Su código es este mismo repo y lo fabrica
  [GitHub](.github/workflows/exe.yml), a la vista.
- Trabaja en `C:/psp-3ds-ports`, que ocupa varios GB mientras compila. Puedes borrarla al acabar.

### En Linux

1. Instala lo necesario. En Ubuntu o Debian:

   ```bash
   sudo apt install git build-essential cmake ninja-build python3-gi gir1.2-gtk-3.0 python3-pil fonts-urw-base35
   ```

   Después [devkitPro](https://devkitpro.org/wiki/Getting_Started) y sus piezas de 3DS:

   ```bash
   sudo dkp-pacman -S 3ds-dev 3ds-libpng 3ds-zlib
   ```

2. Baja este repositorio y abre el instalador:

   ```bash
   git clone https://github.com/nictambulos/psp-3ds-ports
   ```
   ```bash
   cd psp-3ds-ports && ./instalar.py
   ```

3. Elige tu ISO, elige la tarjeta SD (o una carpeta) y pulsa **Crear**.

   ![El instalador](docs/fotos/instalador.png)

Te deja esto, listo para la raíz de la SD:

```
3ds/gow-psp/   gow-psp.3dsx · image.bin · ghost-of-sparta.iso · videos/
3ds/pw-psp/    pw-psp.3dsx  · image.bin · peace-walker.iso    · videos/
cias/          gow-psp.cia  · pw-psp.cia
```

- Abre el `.3dsx` desde el Homebrew Launcher, **o** instala el `.cia` con FBI. Los dos usan la misma carpeta `3ds/...`, así
  que esa carpeta hace falta siempre.
- Compilar tarda varios minutos. Las cinemáticas, bastante más: puedes dejarlas fuera y el juego las salta.
- Para **actualizar**, marca *Solo actualizar el programa*. No toca tus partidas (`3ds/.../ms0/PSP/SAVEDATA`), pero haz una
  copia antes.

Sin ventana: `./instalar.py JUEGO.iso /ruta/de/la/SD [--sin-cinematicas] [--solo-programa]`

## Controles

| PSP | 3DS |
|---|---|
| Stick y cruceta | Stick y cruceta |
| ✕ ○ △ □ en God of War | A B X Y |
| ○ ✕ △ □ en Peace Walker | A B X Y |
| L, R, Start, Select | L, R, Start, Select |
| Rodar en God of War | Stick + toque corto de R |
| Cámara en Peace Walker | X arriba, B abajo, Y izquierda, A derecha |

## Cómo funciona

1. `gow_disc` descifra el programa principal de tu ISO.
2. `recomp/` lo traduce, función a función, de Allegrex (la CPU de la PSP) a C. En Peace Walker también tres módulos que el
   juego carga sobre la marcha.
3. devkitARM compila ese C junto con `runtime/`, que hace de PSP: hilos, archivos, sonido y un traductor de los gráficos de la
   PSP a la PICA200 de la 3DS.
4. El juego va en un núcleo; la traducción de gráficos y las voces, en el otro.

La memoria del juego está en la misma dirección que en la PSP, así que una lectura del juego es una lectura de la consola, sin
conversiones. De ahí sale buena parte de la velocidad.

## Hecho con IA

Lo digo claro: **el trabajo técnico de estos ports lo ha hecho una IA**, Claude de Anthropic con Claude Code (también pasaron
por aquí otros asistentes de IA). Eso incluye el código para 3DS, las optimizaciones, el instalador y este texto. Mi parte ha
sido dirigir, decidir y probar en mi Old 3DS. El proyecto del que parte también declara haberse hecho con ayuda de Claude.

Puede haber errores que una persona experta vería enseguida. Si ves uno, abre un issue.

## Créditos

- **[DrummingBird1/gow-psp-recomp](https://github.com/DrummingBird1/gow-psp-recomp)** (GPL-3.0): la base de todo. El
  recompilador y el entorno original, hechos para llevar los God of War de PSP a PC, son suyos. Sin ese proyecto no habría port.
- **[PPSSPP](https://github.com/hrydgard/ppsspp)**, de Henrik Rydgård y colaboradores: descifrado, ATRAC3+ y la referencia de
  cómo se comporta una PSP.
- **[devkitPro](https://devkitpro.org)**, **libctru** y **citro3d**; **[Luma3DS](https://github.com/LumaTeam/Luma3DS)**.
- **[OpenH264](https://github.com/cisco/openh264)** de Cisco, **FFmpeg**, **libkirk**, **xBRZ** y **libchdr**.
- **[makerom](https://github.com/3DSGuy/Project_CTR)** y **[bannertool](https://github.com/carstene1ns/3ds-bannertool)** para
  el `.cia`; **[Azahar](https://github.com/azahar-emu/azahar)** para las pruebas.
- Santa Monica Studio, Ready at Dawn, Kojima Productions, Sony y Konami: los juegos son suyos.

Detalle y licencias en [CREDITS.md](CREDITS.md).

## Legal

- Proyecto de aficionados, gratis y sin ánimo de lucro. **Sin relación, apoyo ni autorización** de Sony Interactive
  Entertainment, Santa Monica Studio, Ready at Dawn, Konami, Kojima Productions ni Nintendo. Los nombres y marcas son de sus
  dueños y solo se usan para decir con qué juego funciona.
- **Necesitas una copia tuya y legal del juego**, volcada por ti según las leyes de tu país. No pidas ISOs ni archivos aquí: esos
  issues se cierran.
- **No compartas lo que fabrica el instalador.** Los `.3dsx`, `.cia` e `image.bin` llevan dentro código del juego.
- Las capturas son solo ilustrativas; las imágenes de los juegos pertenecen a sus dueños y no entran en la licencia.
- El código se publica con **[GPL-3.0](LICENSE)**, igual que el proyecto original, y **sin ninguna garantía**. Lo usas bajo tu
  responsabilidad: haz copia de tu SD.
- Si eres titular de derechos y algo te preocupa, abre un issue y se atiende.

---

## English

**Unofficial, AI-made ports of two PSP games to the original Nintendo 3DS.** The game's code is statically recompiled to C and
built for the 3DS, over a runtime that stands in for the PSP.

- **Tested ONLY on an Old 3DS.** Never tried on a New 3DS, 2DS or any XL model.
- **God of War: Ghost of Sparta (UCES01401)**: playable beta, 22 to 30 fps measured on the console depending on the scene.
- **Metal Gear Solid: Peace Walker (ULES01372)**: **far less mature than God of War**. Only the tutorial area has been tested,
  at 19 to 20 fps.
- Neither game has been finished on the console. Expect crashes and save often. The fix for leaving with HOME is not confirmed on
  hardware yet, and the `.cia` is less tested than the `.3dsx`.
- God of War has crashed in fights on two Old 3DS consoles, the last time with v0.2. v0.3 has a wider protection, **not tried on a
  console yet**, and **the cause is not known**: it does not happen in the emulator. If it closes, please send `log.txt` from
  the game's folder on the SD card.
- **No game content here**, and no ready-made binaries. `./instalar.py` asks for **your own ISO** and builds the `.3dsx`, the
  `.cia` and the SD folder on your PC.
  **On Windows:** run [PSP-Recomp-3DS.exe](https://github.com/nictambulos/psp-3ds-ports/releases/latest/download/PSP-Recomp-3DS.exe).
  Everything is inside: no Python, Ubuntu or devkitPro to install. Experimental. It converts the movies too, which takes the longest: untick them to leave them out. Do not share what it makes: it contains the game's code.
- **AI use:** Claude (Anthropic), through Claude Code, did the technical work, and other AI assistants took part. I directed it
  and tested on my console.
- Based on **[gow-psp-recomp](https://github.com/DrummingBird1/gow-psp-recomp)** by DrummingBird1, and published under the same
  licence, **GPL-3.0**. All [credits](CREDITS.md).
- Not affiliated with or endorsed by Sony, Santa Monica Studio, Ready at Dawn, Konami, Kojima Productions or Nintendo.
