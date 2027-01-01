@echo off
rem PSP Recomp 3DS for Windows: double click, or drop your ISO on this file.
rem Everything is built inside Ubuntu (WSL2) by 3ds/windows.sh. EXPERIMENTAL: see README.md.
setlocal DisableDelayedExpansion
chcp 65001 >nul
title PSP Recomp 3DS
pushd "%~dp0"
if not exist "3ds\windows.sh" goto incomplete
if not defined WSL_EXE set "WSL_EXE=wsl.exe"
set "WSL_UTF8=1"
echo PSP Recomp 3DS - Windows (experimental)
echo.

set "DISTRO="
for %%D in (Ubuntu Ubuntu-24.04 Ubuntu-22.04) do call :try %%D
if not defined DISTRO goto nowsl

set "PSP_ISO=%~f1"
if "%~1"=="" set "PSP_ISO="
if defined PSP_ISO goto haveiso
echo Elige tu ISO en la ventana que se abre / Pick your ISO in the window...
for /f "usebackq delims=" %%I in (`powershell.exe -NoProfile -STA -Command "[Console]::OutputEncoding=[Text.Encoding]::UTF8; Add-Type -AssemblyName System.Windows.Forms; $d=New-Object System.Windows.Forms.OpenFileDialog; $d.Title='PSP ISO'; $d.Filter='PSP ISO (*.iso)|*.iso'; if($d.ShowDialog() -eq 'OK'){$d.FileName}"`) do set "PSP_ISO=%%I"
if not defined PSP_ISO goto noiso
:haveiso
if not exist "%PSP_ISO%" goto noiso
if not exist "salida" mkdir "salida"
set "PSP_OUT=%~dp0salida"
set "PSP_REPO=%~dp0."
rem Movies take very long, so they are left out (the game skips them). To convert them: instalar.bat GAME.iso movies
set "PSP_MOVIES=0"
if /i "%~2"=="movies" set "PSP_MOVIES=1"
rem /p: WSL turns these into Linux paths by itself
set "WSLENV=PSP_ISO/p:PSP_OUT/p:PSP_REPO/p:PSP_MOVIES"
"%WSL_EXE%" -d %DISTRO% --exec bash 3ds/windows.sh
set "RC=%errorlevel%"
if "%RC%"=="42" goto devkit
if not "%RC%"=="0" goto failed
echo.
echo LISTO / DONE. Copia la carpeta "3ds" a la SD / Copy the "3ds" folder to your SD card.
start "" explorer.exe "%~dp0salida"
goto end

:try
if defined DISTRO goto :eof
"%WSL_EXE%" -d %1 --exec true >nul 2>nul
if "%errorlevel%"=="0" set "DISTRO=%1"
goto :eof

:nowsl
echo Hace falta Ubuntu dentro de Windows (WSL2). Es gratis, de Microsoft, y ocupa unos GB.
echo This needs Ubuntu inside Windows (WSL2). It is free, from Microsoft, and takes a few GB.
echo.
set "ANSWER="
set /p "ANSWER=Instalarlo ahora? / Install it now? [s,y = si/yes, Enter = no]: "
if /i "%ANSWER%"=="s" goto getwsl
if /i "%ANSWER%"=="y" goto getwsl
goto end
:getwsl
"%WSL_EXE%" --install -d Ubuntu
echo.
echo Reinicia el PC, abre "Ubuntu" una vez para crear tu usuario, y vuelve a abrir este archivo.
echo Restart the PC, open "Ubuntu" once to create your user, then open this file again.
goto end

:devkit
echo.
echo Se abre la pagina de devkitPro. Guarda "install-devkitpro-pacman" en la carpeta de este archivo y abrelo de nuevo.
echo The devkitPro page opens. Save "install-devkitpro-pacman" in this file's folder, then open this file again.
start "" "https://apt.devkitpro.org/install-devkitpro-pacman"
goto end

:incomplete
echo Falta 3ds\windows.sh. Extrae el ZIP entero antes de abrir este archivo.
echo 3ds\windows.sh is missing. Extract the whole ZIP before opening this file.
goto end
:noiso
echo No hay ISO. / No ISO chosen.
goto end
:failed
echo.
echo No ha terminado: el motivo esta arriba. / It did not finish: the reason is above.
:end
popd
echo.
pause
