# kwinshot - a leaner Spectacle alternative.

Fast KWin-native screenshots for KDE Wayland, without Spectacle startup delay. (see https://bugs.kde.org/show_bug.cgi?id=442876)

`kwinshot` uses a small native Qt selector and KWin's
`org.kde.KWin.ScreenShot2` API to capture screenshots directly through the
compositor.

https://github.com/user-attachments/assets/d9db2974-d909-44af-84b9-8d45209eb98f

## Features

- Region screenshots from a frozen frame by default.
- Active-window screenshots.
- Current-screen screenshots.
- Whole-workspace screenshots across all outputs.
- Multi-monitor region selections.
- Clipboard, file, and stdout output.
- Theme-aware selection border with an optional color override.
- KDE shortcut actions for each capture mode.

## Requirements

- KDE Plasma Wayland session with KWin.
- Qt 6 development packages: Core, Gui, Widgets, DBus.
- CMake and a C++17 compiler.
- `wl-copy` from `wl-clipboard` for clipboard output.
- `desktop-file-validate` from `desktop-file-utils` is optional but used by the
  installer when available.

## Install

```sh
./install.sh
```

The installer builds in `./build`, installs to `/usr/local`, fixes the
root-owned file permissions needed by KWin's restricted screenshot API, and
refreshes KDE's service cache.

Equivalent manual install:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build --prefix /usr/local
sudo chown root:root /usr/local/bin/kwinshot /usr/local/share/applications/net.local.kwinshot.desktop
sudo chmod 755 /usr/local/bin/kwinshot
sudo chmod 644 /usr/local/share/applications/net.local.kwinshot.desktop
kbuildsycoca6 --noincremental
```

## Update

```sh
./update.sh
```

This pulls the latest source with `git pull --ff-only` and runs the installer
again. It refuses to run if the checkout has local changes.

## Uninstall

```sh
./uninstall.sh
```

This removes `/usr/local/bin/kwinshot` and the installed desktop file, then
refreshes KDE's service cache.

## Usage

```sh
kwinshot
kwinshot region
kwinshot active-window
kwinshot active-window --include-decorations
kwinshot active-window --interactive
kwinshot fullscreen
kwinshot fullscreen --screen eDP-1
kwinshot workspace
kwinshot workspace --native-resolution
kwinshot region --file shot.png
kwinshot region --autosave
kwinshot region --autosave --clipboard
kwinshot region --autosave --autosave-dir ~/Shots --autosave-template '{target}_{datetime}' --print-path
kwinshot region --stdout > shot.png
kwinshot region --include-cursor
kwinshot region --no-freeze
kwinshot region --border-color '#ff44aa'
```

By default, region screenshots are cropped from the frozen frame shown by the
selector. Use `--no-freeze` to select and capture the live desktop instead.
The selection border uses your Qt/KDE theme accent or highlight color by
default. Use `--border-color` to override it for one command.

After selecting a region, use the small selector buttons to copy or save the
screenshot. `Enter`/`Ctrl+C` copies, and `Ctrl+S` opens the save dialog. Saving
from the selector also attempts to copy the saved PNG to the clipboard.

Targets:

- `region`: select a rectangular region.
- `active-window`: capture the active window, or pick a window with `--interactive`.
- `fullscreen`: capture the active screen immediately, or pick a screen with `--interactive`.
- `workspace`: capture the whole virtual desktop across all outputs.

Outputs:

- Clipboard is the default.
- `--file path` writes a PNG file.
- `--autosave` writes a timestamped PNG to `~/Pictures/Screenshots`.
- `--autosave-dir path` changes the autosave directory. A leading `~/` is
  expanded to your home directory.
- `--autosave-template template` changes the autosave filename. The template
  supports `{datetime}`, `{date}`, `{time}`, and `{target}`. `.png` is added
  automatically when omitted.
- Add `--clipboard` to `--file` or `--autosave` to also copy the PNG.
- `--print-path` prints the saved path for `--file` or `--autosave`.
- `--stdout` writes PNG bytes to stdout.

Selector options:

- `--interactive`: use KWin's picker for supported targets.
- `--screen name`: capture a named output with the `fullscreen` target.
- `--include-cursor`: include the mouse cursor in the captured image.
- `--include-decoration`/`--include-decorations`: include window decorations in active-window captures.
- `--native-resolution`: ask KWin for native output resolution instead of logical resolution for non-region targets.
- `--no-freeze`: capture the live desktop after selection.
- `--border-color color`: set the selection border color. Qt color names and
  hex values such as `#3daee9` are supported.

## KDE shortcuts

The desktop file exposes separate KDE actions:

- `Capture Rectangular Region` runs `kwinshot region`.
- `Capture Monitor Under Cursor` runs `kwinshot fullscreen --capture` (Print).
- `Capture Region with Saved Settings` runs `kwinshot region --capture` (Ctrl+Print).
- `Capture Active Window` runs `kwinshot active-window`.
- `Capture Current Screen` runs `kwinshot fullscreen`.
- `Capture Workspace` runs `kwinshot workspace`.
- `Capture Region to Clipboard` runs `kwinshot region --clipboard`.

After installing, open KDE's shortcut settings and bind these installed KWinShot
actions directly. Custom-command shortcuts can also work after a system install,
but the installed actions are the safest path because they keep KDE's app
identity tied to the trusted desktop file.

## KDE authorization

KWin's `ScreenShot2` API is restricted. `kwinshot` is intended to be installed
as a normal native executable with a system desktop file. The installer keeps
the binary and desktop file root-owned so KWin can authorize the app.

If you get `NoAuthorized` errors, check that `/usr/local/bin/kwinshot` and
`/usr/local/share/applications/net.local.kwinshot.desktop` are root-owned. Also
make sure a local desktop-file clone in `~/.local/share/applications` is not
shadowing the installed system entry.

## Limitations

- KDE Plasma Wayland only.
- `fullscreen` means one physical screen. Use `workspace` for the whole virtual
  desktop across all monitors.
- Cross-monitor region selections are supported. On mixed-scale monitor setups,
  the selection overlay can appear offset or scaled while dragging between
  outputs. Single-monitor selections and same-scale cross-monitor selections are
  the most reliable.
  
## Acknowledgments

* **seth (Arch Linux Forums):** Special thanks for [articulating the necessity](https://bbs.archlinux.org/viewtopic.php?id=298864) of using a privileged `.desktop` file to interface with restricted KWin APIs. This tool is a direct implementation of that architectural approach to solving the "NoAuthorized" error on Wayland.

## License

MIT


## Custom fork: app-based screenshot names

Install [kdotool](https://github.com/jinliu/kdotool) (Plasma 6) in your PATH before using app-based names. The focused window PID is queried before the overlay appears; executable names retain case and Wine .exe arguments are detected on a best-effort basis. If the PID cannot be resolved, the name is `unknown`.

The configured region action defaults to Ctrl+Print Screen. Reassign Spectacle's Print shortcut in KDE Settings if it conflicts. Region cancellation creates no screenshot or monthly folder. Default output is `/mnt/share/Screenshots/YYYY-MM/app_random.png`. Ensure the share is mounted and writable before capturing.

Optional configuration in `~/.config/kwinshot/config.json`:

```json
{"save_directory":"/mnt/share/Screenshots","folder_template":"YYYY-MM","filename_template":"{app}_{random}","random_length":10}
```

Set folder_template to an empty string to disable monthly folders. The original CLI capture modes remain available. Use `kwinshot region --autosave --clipboard --print-path` to test saving, or omit --clipboard to save without copying.


## Graphical settings

Launch KWinShot from the application menu or run `kwinshot --settings`. Change the directory, filename template, random length, monthly folders, clipboard, freeze, cursor, delay and border color. The live preview is illustrative and does not create files. Save applies the settings to subsequent captures; Cancel discards changes. Restore Defaults resets the form (Save to persist). Print Screen uses **Capture Monitor Under Cursor** (`kwinshot fullscreen --capture`); Ctrl+Print Screen uses **Capture Region with Saved Settings** (`kwinshot region --capture`). Rebind both in KDE if needed. Explicit output options remain available.

Both configured shortcuts use the same saved output preferences. The fullscreen shortcut asks KWin for the current cursor position via `kdotool getmouselocation` and captures only that named output. If detection fails it exits rather than silently capturing the wrong monitor. The app filename still comes from the focused window. Old `capture_target` settings no longer override the shortcut modes. Test with `kwinshot fullscreen --capture --print-path` and `kwinshot region --capture --print-path`.


### Capture troubleshooting

Bare `kwinshot region` and `kwinshot fullscreen` now also use the saved output preferences, so previously registered KDE actions work with autosave. For explicit clipboard-only capture use `--clipboard`. Cursor-monitor lookup uses KWin's output name where available, with a fallback to shell-format cursor coordinates. A single connected monitor needs no cursor query. Capture and output failures now display an error dialog for autosave modes. To test, run `kwinshot region --capture --print-path --debug` and `kwinshot fullscreen --capture --print-path --debug` in a terminal.


### Capture feedback sound

A quiet, original 110 ms confirmation sound plays after a screenshot is successfully saved or copied to the clipboard. Cancelling a capture or failing before output does not play it. Raw PNG stdout stays silent. The sound is enabled by default; disable **Play a sound after capture** in `kwinshot --settings`, or set `"capture_sound": false` in config.json. The settings dialog also includes a Preview sound button. Playback uses `pw-play` (PipeWire) or `paplay` (PulseAudio compatibility); if neither is installed, captures still work without sound. On Arch/CachyOS, `pipewire-audio` provides `pw-play` on current installations (check with `command -v pw-play`). No audio files are downloaded.


### System tray and login startup

Open `kwinshot --settings` and enable **Start KWinShot in the system tray at login**, then Save. This creates a standard per-user KDE autostart entry at `~/.config/autostart/net.local.kwinshot-tray.desktop` (or under `$XDG_CONFIG_HOME`). It also launches the tray immediately. Startup is disabled by default; unchecking and saving removes the entry without stopping an already running tray. You can manually launch it using **Show tray icon now**, the desktop action, or `kwinshot --tray`.

Right-click the camera icon to capture the cursor monitor, a region, or all monitors; open settings or the screenshots folder; or quit the tray. Clicking the icon opens settings on desktops that send click activation. Tray captures use the same output settings as keyboard captures. No extra dependencies. The tray uses a separate instance lock, and quitting it does not disable KDE shortcuts or login startup. KDE may put the icon in the hidden-items area. Before uninstalling, disable startup and quit the tray, or remove the autostart entry manually.


## Local-first release

The default primary destination is the XDG Pictures directory plus `Screenshots` (usually `~/Pictures/Screenshots`). If the previous configuration explicitly used `/mnt/share/Screenshots`, it is automatically treated as the second destination with required mount point `/mnt/share`. Other explicitly chosen primary directories are retained. Nothing is moved or deleted. New installations have no secondary destination by default.

In Settings > Saving, choose a secondary directory to keep a second copy of the exact same file and relative monthly path. For a network share set its exact mounted root (e.g. `/mnt/share`); the worker will not intentionally write into an unmounted directory. Queued copies are stored as private local job metadata and depend on the original local file remaining available. The tray retries every minute; use Advanced > Retry pending copies now or `kwinshot --sync-pending` without the tray. Jobs retain their original destination even if settings change. Existing different files at the destination are not intentionally overwritten; such jobs remain pending. If retry is disabled, the second copy is attempted synchronously once. A failed second copy never discards the successful primary capture.

Settings tabs: General (startup/tray/history), Saving (primary/secondary, filename, PNG/JPEG/WebP, quality), Capture (cursor/freeze/clipboard), Feedback (notifications, sounds, volume, custom WAV), Advanced (OCR language and retry status). PNG is lossless; JPEG/WebP quality controls lossy output. Clipboard output remains PNG. WebP requires the Qt image format plugin; only available encoder formats are shown.

Optional Arch/CachyOS packages: `sudo pacman -S --needed libnotify qt6-imageformats tesseract tesseract-data-eng`. For Hungarian OCR add `tesseract-data-hun`, and choose `eng+hun` in Advanced. OCR is offline, copies text without saving an image, and can be launched with `kwinshot region --ocr` or the new KDE shortcut action. Notifications use notify-send with Open, Open folder and Delete (trash with confirmation). History scans the current primary folder, with thumbnail previews, inferred app filter, search, date and open/copy/delete actions. The newest 300 matching entries are displayed; deletion is blocked while a copy is queued. No built-in screenshot editor.

PNG compression (0–9) is configurable independently of lossy quality. Advanced also includes an optional debug output setting. All settings are local; debug output goes to stderr, not an uploaded log.


### Sound and mirrored deletion fix

Built-in sounds now use distinct waveforms, sample-level volume control and audio-player fallback. Custom WAV playback honors the selected volume; failed previews show the audio backend error. Save settings to apply them to subsequent captures. Delete in history or notifications confirms before moving the local screenshot to trash and permanently removing a byte-identical secondary copy. Offline secondary deletion is queued and retried by the tray worker. Pending copy jobs are canceled under the same queue lock. New captures retain their original mirror path; older ones use the current configured mirror path if no queued job exists. Unrelated or modified secondary files are never intentionally removed. Restart the tray after updating to use the new retry worker.
