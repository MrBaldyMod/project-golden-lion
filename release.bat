@echo off
set "GAME_EXE=MOHF"
cd /d "%~dp0"
rem the version for the zip name: release.bat 0.5.2, or else the tag on the commit being packed (v0.5.2)
set "VERSION=%~1"
if not defined VERSION for /f "usebackq tokens=*" %%t in (`git describe --tags --exact-match 2^>nul`) do set "VERSION=%%t"
if not defined VERSION (echo Give the version: release.bat 0.5.2, or tag this commit vX.Y.Z first. & exit /b 1)
if /i "%VERSION:~0,1%"=="v" set "VERSION=%VERSION:~1%"
set "OUT=out\build\release"
rem the Visual C++ runtime beside the executable, so a fresh Windows install needs nothing more
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
for /d %%v in ("%VSDIR%\VC\Redist\MSVC\1*") do for /d %%c in ("%%v\x64\Microsoft.VC*.CRT") do set "VCRUNTIME=%%c"
if not exist "%VCRUNTIME%\vcruntime140.dll" (echo Visual C++ runtime not found: install Visual Studio with the C++ workload & exit /b 1)
rem Microsoft's HLSL compiler from the Windows SDK's redistributables: Linux players' Wine/Proton loads it in place of
rem its own (WINEDLLOVERRIDES in recomplauncher.json); Windows keeps using its own copy
set "D3DCOMPILER=%ProgramFiles(x86)%\Windows Kits\10\Redist\D3D\x64\d3dcompiler_47.dll"
if not exist "%D3DCOMPILER%" (echo d3dcompiler_47.dll not found in the Windows SDK's Redist\D3D\x64: install the Windows SDK & exit /b 1)
if not exist "%OUT%\%GAME_EXE%.exe" call build.bat || exit /b 1
rem the local dev tools (src\dev, MOHF_DEV) never go in a release: neither the setting nor their code in the exe
findstr /b /c:"MOHF_DEV:BOOL=ON" "%OUT%\CMakeCache.txt" >nul 2>nul && (echo %OUT% has MOHF_DEV=ON: configure it with -DMOHF_DEV=OFF and build again. & exit /b 1)
findstr /m /c:"MOHF dev build" "%OUT%\%GAME_EXE%.exe" >nul 2>nul && (echo %OUT%\%GAME_EXE%.exe has the dev tools in it: build it again without MOHF_DEV. & exit /b 1)
rem the configure step writes where the SDK is
if not exist "%OUT%\sdk_dir.txt" cmake --preset release >nul || exit /b 1
if not exist "%OUT%\sdk_dir.txt" echo %OUT%\sdk_dir.txt was not written, update the SDK. && exit /b 1
set /p SDK=<out\build\release\sdk_dir.txt
rem the version, system and processor in the name: RecompLauncher picks the download for a PC by them
set "ZIP=%GAME_EXE%-v%VERSION%-Windows-x64.zip"
del /q "%ZIP%" 2>nul
rem an empty assets folder beside the exe, where the game (files or .iso) goes
rd /s /q "%OUT%\release" 2>nul
mkdir "%OUT%\release\assets"
rem only the runtime DLLs the executables import; xbe_recomp.exe needs its own copy, Windows only looks beside the
rem exe it starts
del /q "%OUT%\compiler\*.dll" 2>nul
for %%f in (msvcp140 vcruntime140) do copy /y "%VCRUNTIME%\%%f.dll" "%OUT%\compiler\" >nul
rem the art the game loads beside the exe (blood textures), if the resources folder is there
set "RES="
if exist resources\ set "RES=.\resources"
rem the boot splash, shown beside the exe until the game window opens
set "SPLASH="
if exist splash.png set "SPLASH=.\splash.png"
rem the compiler folder without its work folder: no game code goes in the zip, the first start builds it
rem recomplauncher.json at the top beside the exe: RecompLauncher sets the game up and starts it from it
7z a "%ZIP%" ".\%OUT%\%GAME_EXE%.exe" .\recomplauncher.json %SPLASH% %RES% ".\%OUT%\release\assets" ".\%OUT%\compiler" ".\%OUT%\dxcompiler.dll" ".\%OUT%\dxil.dll" "%D3DCOMPILER%" .\README.md "%SDK%\THIRD_PARTY.txt" "%VCRUNTIME%\msvcp140.dll" "%VCRUNTIME%\vcruntime140.dll" "%VCRUNTIME%\vcruntime140_1.dll" -xr!work
