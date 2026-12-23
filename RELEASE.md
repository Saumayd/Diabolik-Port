# Diabolik Port 0.2.0 — Windows x64 release candidate

The Windows player runs the supplied game executable through an ARM and Thumb interpreter. It needs no compiler, developer tools or precompiled game modules.

## Install

1. Download `Diabolik-Port-Host-WMF-Windows-x64.zip` and its matching `.sha256` file. The separate source archive is for developers.
2. To verify the download in PowerShell, run `Get-FileHash .\Diabolik-Port-Host-WMF-Windows-x64.zip` and compare it with the checksum file.
3. Extract the entire ZIP and open **Diabolik Port.exe**. Choose the matching decrypted Limited V Edition (PCSG00272) `eboot.bin`. Keep the four original CPK archives in the adjacent `data` directory.
4. Press **C** to confirm and **V** to cancel. **F1** opens the controls. Hold Shift while starting to change the game folder.

The player remembers your selection and stores saves under `%LOCALAPPDATA%\Diabolik Port\PCSG00272\savedata0`. No game files, translations or saves are included. Only the tested executable revision is supported.

## Testing and limits

Hidden Windows tests on a clean `PATH` verified full unskipped boot to the illustrated title, direct/CPU/software WMF video paths, New Game (`Start`/`Load`/`Option`), English Name Entry, opening moon dialogue, and a full Save Slot 3 → fresh-process Reload Slot 3 roundtrip restoring Ayato Dark 02. The WMF ending movie, other routes, physical controller input, audible output and other PCs still need testing. Startup can take several minutes.

## Source and notices

The host source is MIT licensed. The default WMF Windows package uses native Windows Media Foundation for H.264 decoding and bundles only 4 MSYS2 runtime DLLs (`SDL2.dll`, `libstdc++-6.dll`, `libgcc_s_seh-1.dll`, `libwinpthread-1.dll`) with no FFmpeg or codec DLLs. See `Notices/Runtime libraries.txt` and `Notices/Runtime sources.txt` in the ZIP, plus the matching host source archive. The game and any translations remain separate.
