@echo off
setlocal
pushd "%~dp0" || exit /b 1
set "PATH=C:\msys64\ucrt64\bin;%PATH%"
set "DIABOLIK_FAST=1"
if not defined DIABOLIK_GPU_GXM set "DIABOLIK_GPU_GXM=1"
if not exist "build\targets\limited_v\diabolik_limited_v.exe" (
    echo This launcher needs a prepared Limited V installation.
    echo The source preview builds the host and tools. See BUILDING.md for details.
    goto failed
)
if not exist "gamefile\app\PCSG00272\eboot.bin" (
    echo Game files missing from gamefile\app\PCSG00272.
    goto failed
)
echo C or left click confirms. V or right click cancels. Space opens Start.
echo F1 controls. F3 FPS. F8 mute. F9 and F10 volume. F11 fullscreen.
"build\targets\limited_v\diabolik_limited_v.exe" %*
if errorlevel 1 goto failed
popd
exit /b 0
:failed
if "%~1"=="" pause
popd
exit /b 1
