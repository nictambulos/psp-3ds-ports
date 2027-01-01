#!/bin/bash
# Started by instalar.bat inside Ubuntu (WSL2): installs what is missing, then runs instalar.py.
# PSP_REPO, PSP_ISO, PSP_OUT: Linux paths (WSLENV converts them). PSP_MOVIES: 1 or 0.
# Ends with 42 when devkitPro's own installer has to be downloaded by hand.
set -u
say() { printf '\n== %s\n' "$*"; }
die() { printf '\n%s\n' "$*" >&2; exit 1; }
[ -d "${PSP_REPO:-}" ] && [ -f "${PSP_ISO:-}" ] && [ -d "${PSP_OUT:-}" ] || die "Windows no ha pasado bien las rutas / Bad paths: '${PSP_REPO:-}' '${PSP_ISO:-}' '${PSP_OUT:-}'"

PACKAGES="build-essential cmake ninja-build python3 python3-pil fonts-urw-base35 wget"
if ! dpkg -s $PACKAGES >/dev/null 2>&1; then
    say "Instalando herramientas: pide tu clave de Ubuntu / Installing tools: asks for your Ubuntu password"
    sudo apt-get update && sudo apt-get install -y $PACKAGES || die "apt ha fallado / apt failed"
fi

DKP=${DEVKITPRO:-/opt/devkitpro}
have_dkp() { [ -x "$DKP/devkitARM/bin/arm-none-eabi-gcc" ] && [ -f "$DKP/libctru/lib/libcitro3d.a" ] && [ -f "$DKP/portlibs/3ds/lib/libpng16.a" ]; }
if ! have_dkp; then
    if ! command -v dkp-pacman >/dev/null; then
        say "Instalando devkitPro / Installing devkitPro"
        [ -e /etc/mtab ] || sudo ln -s /proc/self/mounts /etc/mtab  # (pacman wants it; WSL may lack it)
        get=$(mktemp); by_hand=$(ls "$PSP_REPO"/install-devkitpro-pacman* 2>/dev/null | head -1)
        if [ -n "$by_hand" ]; then tr -d '\r' < "$by_hand" > "$get"
        else wget -q -O "$get" https://apt.devkitpro.org/install-devkitpro-pacman; fi
        # (their site answers some computers with a web page)
        if ! head -1 "$get" | grep -q '^#!' || ! grep -q devkitpro "$get"; then rm -f "$get"; echo "devkitPro no deja bajarlo desde aqui / devkitPro refused the download"; exit 42; fi
        sudo bash "$get" || die "El instalador de devkitPro ha fallado / devkitPro's installer failed"
        rm -f "$get"
    fi
    sudo dkp-pacman -Sy --needed --noconfirm 3ds-dev 3ds-libpng 3ds-zlib || die "dkp-pacman ha fallado / dkp-pacman failed"
    have_dkp || die "devkitPro no ha quedado completo / devkitPro is incomplete"
fi
export DEVKITPRO=$DKP

# Building on the Windows disk is very slow: it is done in the Ubuntu one, which keeps build/ for the next time
WORK=$HOME/psp-3ds-ports-windows
mkdir -p "$WORK" && tar -C "$PSP_REPO" --exclude=./build --exclude=./salida --exclude=./.git --exclude='*.iso' --exclude='*.ISO' -cf - . | tar -C "$WORK" -xf - || die "No se ha podido copiar el programa / Could not copy the program"

jobs=$(nproc); memory=$(awk '/MemAvailable/ { print int($2 / 1500000) }' /proc/meminfo)  # (1.5 GB for each)
[ "$memory" -lt "$jobs" ] && jobs=$memory; [ "$jobs" -lt 1 ] && jobs=1; [ "$jobs" -gt 8 ] && jobs=8
options=(--hilos "$jobs"); [ "${PSP_MOVIES:-0}" = 1 ] || options+=(--sin-cinematicas)
cd "$WORK" && exec python3 instalar.py "$PSP_ISO" "$PSP_OUT" "${options[@]}"
