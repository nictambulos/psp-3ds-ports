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

OpenH264 implementa H.264, que puede estar sujeto a patentes en algunos países.

## Hay que tenerlo instalado
[devkitPro/devkitARM](https://devkitpro.org), [libctru](https://github.com/devkitPro/libctru) y
[citro3d](https://github.com/devkitPro/citro3d) (zlib), libpng, zlib, Python y Pillow.

## Fuentes tipográficas
- `runtime/rt_font_data.h` es un mapa de bits de **DejaVu Sans Bold** (licencia de Bitstream Vera y DejaVu).
- Los subtítulos de las cinemáticas se dibujan en tu equipo con **P052** de URW++, si está instalada.

## Herramientas y referencias
[Azahar](https://github.com/azahar-emu/azahar), [Luma3DS](https://github.com/LumaTeam/Luma3DS), [3dbrew](https://www.3dbrew.org)
y la documentación de la comunidad de PSP.

## IA
Código, instalador y textos hechos con Claude (Anthropic) mediante Claude Code, con participación de otros asistentes de IA y pruebas
humanas en una Old 3DS.

## Juegos
God of War es una marca de Sony Interactive Entertainment. Metal Gear Solid es una marca de Konami. Este proyecto no contiene sus
archivos ni tiene relación con ellas.
