# DNLauncher

A reverse-engineered C++ (Win32 / static MFC) source reconstruction of the Dragon Nest game launcher (`DNLauncher.exe`) and background pre-downloader (`DnAutoUpdate.exe`).

## Overview

This repository reconstructs the launcher, `.pak` archive patching subsystem, custom skinned UI controls, and auto-updater from the original 32-bit x86 binaries into buildable C++ source code using CMake and MSVC.

### Reconstructed Components

- **`src/EtFileSystem`** — EyedentityGames `.pak` archive reader, writer, and patcher (versions 10 and 11).
- **`src/Patcher`** — Patch configuration loader (`PatchConfigList.xml`, `PatchInfoServer.cfg`, `LocalURL.ini`, `PatchConfig.cfg`), WinINet resumable HTTP downloader, MD5 verification, and `.pak`/file patch applicator.
- **`src/UI`** — Custom MFC skinned button (`CxSkinButton` / `CCustomSkinButton`), 9-slice progress bar (`CSkinProgress`), and transparent static label (`CColorStatic`).
- **`src/Launcher`** — Main skinned launcher dialog, XML control layout manager, embedded web view, Game Options dialog (`Config.ini`), DX9/DX11 toggle, and client launch handoff.
- **`src/AutoUpdate`** — Background system-tray pre-downloader (`DnAutoUpdate.exe`) with HTTP Range resume and MD5 verification.
- **`src/Common`** — Logging, MD5 checksum, thread, stream, and synchronization utilities.
- **`res/` & `vendor/`** — Reconstructed Win32 resources (dialogs, string tables, icons, skins, XML layouts) and vendored static dependencies (`zlib`, `libpng`, `libjpeg`, `CxImage`, `TinyXML`).

## Building

Requires CMake 3.20+ and Visual Studio with the x86 C++ toolset and static MFC libraries:

```powershell
cmake -A Win32 -B build
cmake --build build --config Release --parallel
```

## License

MIT License — see [LICENSE](LICENSE).
