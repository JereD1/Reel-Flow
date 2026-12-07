# Setting up a new PC for ReelFlow development

This guide covers everything to install and run to build, test and release ReelFlow on a fresh Windows PC.

## 1. Install these programs

| Program | Version | Where to get it | Notes |
|---|---|---|---|
| **Git** | any recent | https://git-scm.com/download/win | Includes Git Bash. |
| **Visual Studio 2022** (Community is fine) | 17.x | https://visualstudio.microsoft.com/vs/ | In the installer, tick the **Desktop development with C++** workload. Under *Individual components*, also tick **Windows 11 SDK (10.0.26100.0)**. The build needs exactly this SDK (see `CMakePresets.json`). |
| **CMake** | 3.28 or newer (4.x works) | https://cmake.org/download/ | Tick "Add CMake to the PATH" during setup. |
| **Python** | 3.10 or newer | https://www.python.org/downloads/ | Tick "Add python.exe to PATH". Needed for the code formatters. |
| **Inno Setup 6** | 6.x | https://jrsoftware.org/isdl.php | Builds `Installer.exe`. It must be installed in the default folder (`C:\Program Files (x86)\Inno Setup 6`). |
| **OBS Studio** | 31 or newer (32.x tested) | https://obsproject.com/download | Used to test the plugin. |
| **GitHub CLI** (optional) | any | https://cli.github.com/ | Lets you watch CI runs and releases from the terminal (`gh run list`). |

After installing, open a new terminal so the PATH changes take effect.

## 2. Code formatters (CI fails without these)

CI checks formatting with clang-format **19.1.1** and gersemi. Install the same versions:

```powershell
python -m pip install --user clang-format==19.1.1 gersemi==0.19.3
```

They are installed into Python's user `Scripts` folder. To find it:

```powershell
python -c "import site; print(site.USER_BASE)"
```

The tools are in `<that folder>\Python3xx\Scripts\`. Add that folder to your PATH, or call the tools by full path.

## 3. Get the code

```powershell
git clone https://github.com/JereD1/Reel-Flow.git obs-clip-director
cd obs-clip-director
git config user.name "JereD1"
```

Use your GitHub no-reply email for commits (GitHub → Settings → Emails).

## 4. Configure and build

The first configure downloads the OBS sources, obs-deps (which includes FFmpeg 7) and Qt 6 into `.deps\`. That takes a while, and it only happens once.

```powershell
cmake --preset windows-x64
cmake --build build_x64 --config RelWithDebInfo
```

To collect the plugin files (the plugin DLL plus the bundled FFmpeg DLLs, `avcodec-61`, `avformat-61`, `avutil-59`, `swresample-5` and `swscale-8`) into `release\`:

```powershell
cmake --install build_x64 --prefix release/RelWithDebInfo --config RelWithDebInfo
```

## 5. Install the build into OBS for testing

Close OBS first. Then build a test installer from **PowerShell** (not Git Bash, which mangles the `/D` arguments):

```powershell
$root = (Get-Location).Path
& "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe" /Qp /DAppVersion=dev "/DSourceDir=$root\release\RelWithDebInfo\obs-reelflow" "/DOutputDir=$root\release" /DOutputBase=obs-reelflow-dev-Installer "$root\build-aux\installer-windows.iss"
```

Run `release\obs-reelflow-dev-Installer.exe` and accept the admin prompt. It installs to `C:\ProgramData\obs-studio\plugins\obs-reelflow`.

Start OBS normally (don't use `--minimize-to-tray`). Check that the plugin loaded: OBS writes its logs to `%APPDATA%\obs-studio\logs`, so search the newest log for `obs-reelflow`.

## 6. Before committing: format the code

```powershell
clang-format -i src/*.c src/*.h src/*.cpp src/*.hpp
gersemi -i CMakeLists.txt
```

## 7. Releasing

Version rule: every push bumps the last number: 0.0.1, 0.0.2, 0.0.3, and so on.

1. Change `"version"` at the bottom of `buildspec.json`, for example to `0.0.5`.
2. Commit and push to `main`.
3. Tag with the plain number (no `v`) and push the tag:

   ```powershell
   git tag 0.0.5
   git push origin 0.0.5
   ```

GitHub Actions builds Windows, macOS and Ubuntu and publishes a release with these files: `Installer.exe`, `Portable.zip`, `x64.zip`, `.pkg`, `.deb`, `.ddeb`, `.tar.xz` and the source code.

If a CI step fails with exit code 126, a script lost its executable bit. Restore it with `git update-index --chmod=+x <file>`.

## 8. Project layout

| File | What it does |
|---|---|
| `src/plugin-main.c` | Registers the sources and the dock. |
| `src/reelflow-clip.c/.h` | ReelFlow's own FFmpeg clip player: frame-accurate trims, slow motion and zoom (through a private Crop filter). |
| `src/reelflow-source.c` | The "ReelFlow (Playlist)" source: blends clips (picture and sound), skips unticked clips, preloads the next clip. |
| `src/reelflow-dock.cpp` | The dock: Play/Pause/Stop, clip tick boxes; double-click a clip to open the editor. |
| `src/reelflow-editor.cpp/.hpp` | The timeline editor, with its own preview (it never plays on OBS's preview or program). |
| `build-aux/installer-windows.iss` | The Inno Setup installer script. |
| `.github/scripts/Package-Windows.ps1` | Builds the Windows zip, Portable.zip and Installer.exe in CI. |

## 9. Known open items

- **Audio delay:** the clip player sends sound out slightly ahead of time, so OBS adds up to about 1 s of audio buffering. Next fix: pace the audio output the same way the video is paced.
- **macOS:** the plugin links FFmpeg 7, but the macOS package doesn't include the FFmpeg libraries yet, so the plugin won't load on macOS.
- **Linux:** the plugin links the system FFmpeg (installing it needs the `libav*-dev` packages listed in `.github/scripts/.Aptfile`).
