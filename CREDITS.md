# Créditos y avisos de terceros · Credits and third-party notices

## Proyecto base
**gow-psp-recomp**, de DrummingBird1 y colaboradores: https://github.com/DrummingBird1/gow-psp-recomp · GPL-3.0.
Este repositorio es una **versión modificada** (diciembre de 2026) a partir del commit `5d835e9`. Cambios principales: entorno para
Nintendo 3DS (gráficos PICA200, sonido, entrada, guardado, memoria), traducción más rápida, soporte de Peace Walker, cinemáticas y
música adaptadas, e instalador. Se ha quitado su lanzador para Windows y su documentación.

## Se descarga al compilar (no está copiado aquí)
| Pieza | Para qué | Licencia |
|---|---|---|
| [PPSSPP](https://github.com/hrydgard/ppsspp) v1.20.4 | Descifrado del programa, ATRAC3/ATRAC3+ | GPL-2.0 o posterior |
| FFmpeg (dentro de PPSSPP) | Partes del decodificador de sonido | LGPL-2.1 o posterior |
| libkirk (dentro de PPSSPP) | Criptografía de la PSP | GPL-3.0 |
| xBRZ, de Zenju (dentro de PPSSPP) | Escalado de texturas en PC | GPL-3.0 |
| [OpenH264](https://github.com/cisco/openh264) v2.6.0, de Cisco | Leer las cinemáticas | BSD-2-Clause |
| [libchdr](https://github.com/rtissera/libchdr) | Leer imágenes CHD | BSD-3-Clause |
| [makerom](https://github.com/3DSGuy/Project_CTR) v0.19.0 | Hacer el `.cia` | MIT |
| [bannertool](https://github.com/carstene1ns/3ds-bannertool) v1.2.3 | Icono y banner | MIT |

`PSP-Recomp-3DS.exe` lleva dentro makerom, bannertool, Python (PSF), Pillow (MIT-CMU), el arranque de PyInstaller (GPL-2.0 con excepción) y dos
herramientas hechas con el código de este repo, PPSSPP, FFmpeg, libkirk y libchdr. Su código fuente es este repo y los enlaces de arriba.

También lleva un compilador y piezas ya compiladas para la 3DS, para no tener que instalar devkitPro. No es un producto de devkitPro ni tiene su apoyo:
| Pieza | Licencia | Código fuente |
|---|---|---|
| GCC 16.1.0 y binutils 2.46.0 | GPL-3.0 (sus bibliotecas, con la excepción de GCC) | [gcc](https://ftp.gnu.org/gnu/gcc/gcc-16.1.0/gcc-16.1.0.tar.xz), [binutils](https://ftp.gnu.org/gnu/binutils/binutils-2.46.0.tar.xz), [parches de devkitPro](https://github.com/devkitPro/buildscripts/tree/610b2a0848ed02be8868b0791e1a4650ba71fd2c/patches) y la receta, [hacer_gcc.sh](3ds/hacer_gcc.sh) |
| GMP, MPFR y MPC (dentro de GCC) | LGPL-3.0 | Los baja la receta, de gnu.org |
| El entorno de `runtime/` ya compilado | GPL-3.0 | Este repo; lo hace [hacer_kit.py](3ds/hacer_kit.py) |
| newlib | BSD y similares | [newlib](https://sourceware.org/newlib/) |
| libctru y citro3d | zlib | [libctru](https://github.com/devkitPro/libctru), [citro3d](https://github.com/devkitPro/citro3d) |
| libpng, zlib, OpenH264, libchdr | Las suyas, libres | Enlaces de arriba |

Los textos de las licencias quedan en `C:/psp-3ds-ports/kit/licencias`.

OpenH264 implementa H.264, que puede estar sujeto a patentes en algunos países.

## Hay que tenerlo instalado en Linux
[devkitPro/devkitARM](https://devkitpro.org), [libctru](https://github.com/devkitPro/libctru) y
[citro3d](https://github.com/devkitPro/citro3d) (zlib), libpng, zlib, Python y Pillow.

## Fuentes tipográficas
- `runtime/rt_font_data.h` es un mapa de bits de **DejaVu Sans Bold** (licencia de Bitstream Vera y DejaVu).
- Los subtítulos de las cinemáticas se dibujan en tu equipo con **P052** de URW++ (AGPL-3.0 con excepción para documentos), que va dentro del `.exe`; en Linux, si está instalada.

## Herramientas y referencias
[Azahar](https://github.com/azahar-emu/azahar), [Luma3DS](https://github.com/LumaTeam/Luma3DS), [3dbrew](https://www.3dbrew.org)
y la documentación de la comunidad de PSP.

## IA
Código, instalador y textos hechos con Claude (Anthropic) mediante Claude Code, con participación de otros asistentes de IA y pruebas
humanas en una Old 3DS.

## Juegos
God of War es una marca de Sony Interactive Entertainment. Metal Gear Solid es una marca de Konami. Este proyecto no contiene sus
archivos ni tiene relación con ellas.
