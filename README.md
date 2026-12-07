# ReelFlow for OBS

An OBS Studio plugin for playing video clips as a playlist, where each clip blends smoothly into the next. It comes with a dock to control and edit the playlist.

## Features (so far)

- **ReelFlow (Playlist)** source: plays a list of clips or folders. Each clip blends into the next (picture and sound), with an adjustable blend length (0 = hard cut). Can loop.
- **ReelFlow dock** (Docks → ReelFlow):
  - the current clip, a seek bar and the time
  - Prev / Play-Pause / Next / Stop
  - double-click a clip to blend into it
  - add clips or folders, remove, reorder
  - blend length and loop
- Works with OBS media controls and hotkeys.

## Planned

- Timeline editor for each clip
- Zoom points
- Slow-motion markers

## Requirements

OBS Studio 31 or newer (64-bit Windows; macOS and Linux build from the same template but are untested).

## Building on Windows

Requires Visual Studio 2022 (C++ tools), CMake 3.28+ and a Windows 10/11 SDK.

```powershell
cmake --preset windows-x64
cmake --build build_x64 --config RelWithDebInfo
```

Install by copying into `C:\ProgramData\obs-studio\plugins\obs-reelflow\`:

- `build_x64\RelWithDebInfo\obs-reelflow.dll` → `bin\64bit\`
- `data\locale\` → `data\locale\`

## License

GPL-2.0, see [LICENSE](LICENSE). Based on [obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate).
