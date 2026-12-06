# Medal of Honor: Frontline (Xbox) recomp — plan

## Game facts

`python tools/xbe_info.py assets/default.xbe` prints these.

| | |
|---|---|
| Title | Medal Of Honor Frontline, title ID `0x4541001A` (EA), region NA, DVD media |
| XBE | retail, SHA-1 `41c0a70f18ad48b39865df4b9854f773ad950ee2`, 1,429,504 bytes |
| Base / image size | `0x00010000` / `0x003EE0A0` |
| Entry | `0x000AC7F4` |
| Kernel thunk | `0x0012D260` (start of `.rdata`) |
| TLS | `0x0013A034` |
| XDK | **1.0.4928** for every library: XAPILIB, D3D8, D3DX8, XGRAPHC, DMUSIC, XBOXKRNL, LIBCMT, DSOUND (plus CalcSig). No LTCG libraries. |

| Section | VA | Virtual size | Notes |
|---|---|---|---|
| `.text` | `0x00011000` | `0x000CB320` | game code (and LIBCMT, XAPI, DMUSIC) |
| `D3D` | `0x000DC320` | `0x000128E0` | D3D8 library |
| `D3DX` | `0x000EEC00` | `0x0002BA18` | D3DX8 library |
| `XGRPH` | `0x0011A620` | `0x000020FC` | XGraphics library |
| `DSOUND` | `0x0011C720` | `0x00008E54` | DirectSound library |
| `XPP` | `0x00125580` | `0x00007CD8` | XInput / peripherals |
| `.rdata` | `0x0012D260` | `0x00015F90` | |
| `.data` | `0x00143200` | `0x002B0518` | only `0x1CDF8` stored in the file |
| `DOLBY` | `0x003F3720` | `0x00007180` | DSP effects image |
| `$$XTIMAGE` / `$$XSIMAGE` | `0x003FA8A0` / `0x003FD0A0` | | title / save icons |

Disc data (`assets/`): EA `.viv` (BIG) archives per level under `DATA/1`–`DATA/7`, `.abk`/`.ast`/`.mus`/`.mpf`
audio, `.mpc` movies in `DATA/MOVIES`, front end in `DATA/SHELL`, loading screens in `DATA/LOADING`, `.xsh`
images, `.xfn` fonts.

## Milestones

| | Milestone | State |
|---|---|---|
| M0 | Repo, template, tools, commit guard | done |
| M1 | Toolchain (VS Build Tools 2022: MSVC libs, Windows SDK, clang/lld, CMake, Ninja) | in progress |
| M2 | XDK 4928 support: signatures, layout, runtime review ([xdk4928.md](xdk4928.md)) | |
| M3 | Recompile and link `MOHF.exe` + `MOHF.dll` | |
| M4 | Boot: EA logo movie, front end, mission 1_1 loads | |
| M5 | Rendering correctness, level by level | |
| M6 | Audio (EA streams, DSound, DSP effects image) | |
| M7 | Full playthrough | |
| later | 60 FPS, widescreen/FOV, mouse and keyboard, PC options menu, release packaging | |

## References (knowledge only, nothing copied)

- XboxXBE-Recomp SDK in `sdk/` (local changes listed in `sdk/LOCAL_CHANGES.md`).
- The GameCube decompilation of the same game (`kyleckroeger/moh-frontline-decomp`): function, class and struct
  names and engine behaviour. Different CPU and compiler, so used only to understand the Xbox code.
