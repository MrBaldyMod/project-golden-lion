<p align="center">
  <img src="https://github.com/user-attachments/assets/15a08a7d-592b-48e2-b2a3-72ef08b80e94" alt="Project Logo" width="1000">
</p>
<p align="center">
Unofficial native PC port of Medal of Honor: Frontline for the OG Xbox, using XBERecomp. Work in progress.
</p>
<p align="center">
<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

> [!NOTE]
> This project does not include any game assets. You must provide the files from your own legally acquired copy of the game to install or build.

## How to Play

- Put your game files in the `assets` folder. This can be an ISO, or the extracted data files.
- Run `MOHF.exe`. The first start compiles the game's code for your PC, this only happens once.
- Recomp settings can be adjusted in `settings.toml` beside the exe.
- Or let [RecompLauncher](https://recomplauncher.com) do it: pick your disc image or game folder, it checks it, compiles the game's code and starts it. For your own scripts or shortcuts, `MOHF.exe --game=<path>` takes the game from that disc image or folder instead of `assets`, and `MOHF.exe --prepare --game=<path>` compiles the game's code without a window and exits.

## Linux and Steam Deck (experimental)

There's no native Linux build: the Windows download runs through [Proton](https://github.com/ValveSoftware/Proton). This isn't confirmed working yet, so reports are welcome.

- **RecompLauncher** - Install its Linux version and add the game. It downloads the Windows build and runs it through Proton with the right settings.
- **Steam** - *Add a Non-Steam Game* and pick `MOHF.exe`. In its Properties, under *Compatibility*, force a recent Proton version. Under *Launch Options*, enter:
  ```
  WINEDLLOVERRIDES="d3dcompiler_47=n,b" %command%
  ```
  On Steam Deck, set this up in Desktop Mode.
- **Lutris, Heroic or Bottles** - Use a Proton or GE-Proton runner and add the environment variable `WINEDLLOVERRIDES` with the value `d3dcompiler_47=n,b`.

The `WINEDLLOVERRIDES` line makes Proton use the shader compiler that comes with the game (`d3dcompiler_47.dll`, Microsoft's) instead of its own, which can't compile all of the game's shaders. The first start compiles the game's code and takes longer than on Windows. Wine from your distribution's packages isn't recommended: its Direct3D 12 support is less complete than Proton's.

## Features

### Display
- **Widescreen** - On a 16:9 monitor the game is shown 16:9 in play: a wider view at the same height, nothing stretched. The compass and ammo sit at the screen's sides (or in the middle, as you choose). Menus and loading screens are stretched to fill the screen; movies keep their 4:3 shape. Set it to 4:3 in PC Options or `settings.toml` for the console picture with bars at the sides.
<img width="1920" height="1080" alt="widescreen_compare" src="https://github.com/user-attachments/assets/0a62aa4c-bc2e-40e1-aab0-a45b8e31a32c" />

- **No TV borders** - The menus and HUD fill the whole screen; the console's title-safe border is optional.
- **FOV options** - Set the field of view in play from 60 to 120 degrees (70 is the default). Aiming and scopes zoom in from it. Cutscenes and mounted guns can keep the game's own 70 (or mounted guns only).
- **High frame rates** - Play at 30, 60, 90, 120, 144, 165, 240 FPS, or Unlocked. Animations, timers, weapons and typed text keep their speed at any frame rate. Main menu stays at 60.
- **Render resolution** - Render the 3D picture at 50% to 200% of your screen's height in PC Options > Graphics: above 100% it is drawn larger and shrunk to fit (smoother edges, more GPU work), below it is cheaper. Applies at once.
- **Gamma** - Brighten dark levels in PC Options > Graphics (0.50 to 2.00, 1.00 is the original picture). Unlike plain brightness it lifts the dark and middle tones while black stays black and white stays white.
- **Anti-aliasing** - SMAA smooths jagged edges on the world and your weapon in play (PC Options > Graphics, off by default). SMAA + TAA also calms the shimmer of thin edges while moving, with adjustable sharpening. The HUD and menus stay sharp.
- **Texture filtering** - Anisotropic filtering (2x to 16x) keeps floors, roads and fences sharp at shallow angles (PC Options > Graphics, off by default).
- **FPS counter** - Shows frame rate and frame time in the top left or top right corner. Turn it on in PC Options > General.
- **Level stats** - Shows your health and the share of the level's enemies killed while playing, to aim for a gold star (95% of the enemies and 75% health at the end). Turn it on in PC Options > General.

### Graphics
- **More bullet holes** - Keep up to 4096 bullet holes before the oldest disappear (512 is the game's default) in PC Options > Graphics > Bullet holes, or up to 16384 with `max_decals` in `settings.toml`. They are drawn in one batch, so a wall full of holes costs little.
- **Blood** - Soldiers hit by bullets leave blood on the wall behind them and on the ground nearby. Splats are cut to the edges of the surface they land on. Fatal headshots give a cloud of blood. Off by default, to keep the original look. Turn it on in PC Options > Graphics; `settings.toml` contains its parameters, `blood_cloud.toml` controls the cloud's look. Splat textures are PNGs in `resources\blood\`.
  - **Your own splat textures** - Put PNGs in `resources\blood\wall\` and `resources\blood\ground\` (beside the exe), up to 8 per folder; each splat picks one at random. Use square images with a transparent background, 512x512 at most (sides of 512, 256 or 128). Splats aren't lit in game, so the image sets their brightness, and they're turned at random angles. Restart the game to see changes; a quick save made earlier brings back the old textures.
- **Bodies stay** - NPC bodies, friend and enemy, stay where they fell with their guns instead of fading away (a knocked-off helmet still disappears). Off by default. Turn it on in PC Options > Graphics > Bodies; `max_corpses` in `settings.toml` sets how many stay (64 by default), past that the oldest fades out.
<p align="center">
  <img src="https://github.com/user-attachments/assets/dd31f4e3-d883-45b2-8427-67d7e94887b8" width="48%" alt="Carnage" />
  <img src="https://github.com/user-attachments/assets/9c35346d-24a1-4414-8f74-453a8c87b3e0" width="48%" alt="Pause menu" />
</p>

### Lighting (experimental)
New lighting the original game doesn't have, on PC Options > Experimental. All off by default, and not yet tuned for every level.
- **Atmosphere** - God rays from the sun and distance fog.
- **Volumetric fog** - Low-lying fog, and a glow in the air around lights.
- **Dynamic lights** - Explosions, muzzle flashes (yours and the enemy's) and fires light up their surroundings, along with lamps placed per level.
- **Shadows** - Short shadows cast from those lights.
- **Ambient occlusion** - Soft shading in corners and where objects meet.

### Sound
- **Full gunshots** - Your gunshots play to the end. In the original, every shot fired by anyone cuts off gunshots still sounding, so in big fights (D-Day most of all) your own shots cut off early and a mounted machine gun cuts off its own. Set `gunfire_tails = false` in `settings.toml` for the console's behavior.
- **Subtitles for English dialogue** - With Subtitles on in the game's Options, lines spoken in English (the D-Day landing craft captain, squad mates, medics) get subtitles too. The original only subtitles German speech: the disc has the other lines in Spanish and Italian only. The English text is in `resources\subtitles.toml` and can be edited. Each line shows when its voice clip starts, for the length of the clip.
- **Movie subtitles** - The intro, mission briefings and other movies can show subtitles too, written as one `.srt` file per movie in `resources\subtitles\movies` (see the `readme.txt` there). Turn them on in PC Options > General > Movie subtitles, under Subtitles (the same switch as the game's own Subtitles option).
- **Cleaner level intro** - At the start of Rough Landing, stray "Let's go" and "Get down! Get down!" shouts no longer cut into the opening dialogue.

### Performance
- **No shader stutter** - Shaders are saved to a cache in `shadercache\` beside the exe, so each one is only compiled once. Shaders that first appear in play are compiled in the background instead of stopping the game (PC Options > Graphics > Async shaders).

### Controller
Supports Xbox, PlayStation and Switch controllers, with hot plugging and rumble.

### Keyboard and Mouse
Rebindable keyboard and mouse controls with direct mouse aim, adjustable mouse and aim sensitivity.

- **Movement** - Diagonals move at full speed, and holding Left Shift walks at an adjustable speed (10-90%).

- **Weapons** - 1, 2, 3 and 4 (or G) go straight to the rifle or submachine gun, the pistol, the bazooka and grenades. Automatic weapons fire as soon as you pull the trigger again.

- **Scopes** - The mouse wheel zooms a sniper scope in and out. Mouse speed matches the zoom.

- **Mouse in the menus** - A pointer in most menus and on the pause screen. Hover to select, click to enter, right-click to go back, and use the wheel to scroll. The pointer hides in play, during movies and while you use the keyboard.

### General
- **PC Options menu** - A PC Options box on the in-game Options screen opens a page of settings in six categories (General, Display, Graphics, Audio, Controls, Experimental), with switches, sliders you can drag and a scrolling list. Changes apply at once, without a restart, and are saved to `settings.toml`.
- **Esc goes back in menus** - Esc acts as Back in the menus and pauses in play. On the main menu, Esc or Backspace asks to quit the game.
- **Quick save and load** - In a mission, F5 saves and F9 loads (rebindable in PC Options > Controls). One slot, kept in `quicksave\MOHF.qsv` beside the exe, so it still loads after a restart: start any mission and press F9. A new version of the exe can't load an older one's quick save.
- **Load your last game at launch** - The game you last saved or loaded is loaded when the game starts, so your progress is in the Mission Log right away; no need to load it by hand each time. With no saved games, the game starts fresh. Set `auto_load = false` in `settings.toml` to start fresh every time, as on console.
- **Skip intro movies** - Turn on PC Options > General > Skip intros to go straight to the main menu at launch, without the EA logo, title and intro movies.

## Planned

- Custom UI elements
- Possible audio sliders?
- Direct3D 11 and Vulkan compatibility

## System Requirements

### Minimum
- **OS**
  - Windows 10 64-bit
  - Linux through Proton (experimental, see above)
- **GPU** with support for Direct3D 12. On Linux: Vulkan 1.3, with NVIDIA's own driver or a recent Mesa for AMD and Intel

## Building

### 1. Clone the Repository
Clone this repository using [Git](https://git-scm.com/).

### 2. Add the Required Game Files
Place your extracted game data files in the `assets` folder. `default.xbe` must be there, with the game's folders beside it.

### 3. Install Dependencies
Install **Visual Studio Build Tools 2022** (the full IDE is not needed) with the C++ build tools workload, a Windows 11 SDK, **C++ Clang tools for Windows** and **C++ CMake tools for Windows**:

```
winget install --id Microsoft.VisualStudio.2022.BuildTools --exact --override "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Llvm.Clang --add Microsoft.VisualStudio.Component.VC.CMake.Project --add Microsoft.VisualStudio.Component.Windows11SDK.22621 --includeRecommended"
```

Then enable the commit guard, which refuses commits that contain game files or generated code:

```
git config core.hooksPath tools/hooks
```

### 4. Build the Project
Run `build.bat`. The first build recompiles the game and takes a while. The exe is written to `out\build\release`.

## Credits

- [Xbox XBE Recomp](https://github.com/TGP482/XboxXBE-Recomp), the recompiler and runtime this is built on.
- [MOHRS-XBERecomp](https://github.com/neonoxd/MOHRS-XBERecomp) for reference and inspiration.
- [moh-frontline-decomp](https://github.com/kyleckroeger/moh-frontline-decomp), the GameCube decompilation, for names and research.
- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) for the overridable function layout and instruction hooks.
- [Zydis](https://github.com/zyantific/zydis) for decoding x86 instructions.
- [toml++](https://github.com/marzer/tomlplusplus) for the configs.
- [SMAA](https://github.com/iryoku/smaa) for anti-aliasing (MIT).
- [Dear ImGui](https://github.com/ocornut/imgui) for the various overlays.
- [SDL](https://github.com/libsdl-org/SDL) for the window, input and controllers.
