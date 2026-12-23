@echo off
setlocal
pushd "%~dp0" || exit /b 1
if exist "Diabolik Port.exe" (
    start "" "Diabolik Port.exe" %*
    popd
    exit /b 0
)
set "PATH=C:\msys64\ucrt64\bin;%PATH%"
if not exist "build\targets\limited_v\diabolik_limited_v_host.exe" (
    echo For the Windows player, extract the player ZIP and run Diabolik Port.exe.
    echo For a source build, see BUILDING.md.
    pause
    exit /b 1
)
"build\targets\limited_v\diabolik_limited_v_host.exe" --portable %*
set "result=%errorlevel%"
if not "%result%"=="0" pause
popd
exit /b %result%
