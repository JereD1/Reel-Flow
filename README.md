# ReelFlow for OBS

An OBS Studio plugin for playing video clips as a playlist, where each clip blends smoothly into the next. It comes with a dock to control and edit the playlist.

## Features (so far)

- **ReelFlow (Playlist)** source: plays a list of clips or folders. Each clip blends into the next (picture and sound), with an adjustable blend length (0 = hard cut). Can loop.
- **ReelFlow dock** (Docks → ReelFlow):
  - the current clip, a seek bar and the time
  - Prev / Play-Pause / Next / Stop
  - double-click a clip to blend into it
  - add clips or folders (or drop them on the dock), remove (Delete key), reorder
  - blend length and loop
- **Timeline editor** (double-click a clip in the dock):
  - the whole playlist on one timeline: drag the playhead between clips, press Delete to remove a clip
  - preview that plays from the playhead on through the playlist (Space)
  - trim with IN / OUT handles, split with S, cut pieces out with Delete, undo and redo
  - zoom points and slow-motion markers that ease in and out
  - a blend length for each clip
- Works with OBS media controls and hotkeys.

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
