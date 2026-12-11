# QuickView Lite

Very basic version of Quickview with most features removed. Just for basic viewing of images. Designed to be used with Keyboard + Mouse.

A stripped-down, fast image viewer for Windows 10/11 (x64), built from
[QuickView](https://github.com/justnullname/QuickView). It keeps QuickView's
decode engine (tiled loading for huge images, prefetching, the separate decode
worker) and drops everything that is not plain viewing.

It installs and runs alongside the full QuickView without sharing anything:
see [Next to the full QuickView](#next-to-the-full-quickview).

![QuickView Lite showing a landscape in the dark theme](docs/screenshots/viewer-dark.png)

## Formats

| Kind | Extensions | Decoder |
| --- | --- | --- |
| Core | jpg, jpeg, jpe, jfif, png, bmp, dib, webp | libjpeg-turbo, Wuffs, libwebp |
| Animated | gif, apng, animated webp/avif/jxl | Wuffs, libwebp, libavif, libjxl |
| Extra | avif, avifs, jxl | libavif (dav1d), libjxl |
| Through WIC | tif, tiff, ico, cur, heic, heif, hif | Windows Imaging Component (HEIC needs the HEIF/HEVC extensions) |
| Video | webm (VP8, VP9, AV1), silent loop | libwebm, libvpx, dav1d |
| Video | mp4 (H.264; HEVC/AV1 with the Windows extensions), silent loop | Media Foundation |

Output is SDR. A .webm or .mp4 file you open directly always plays; whether
the others in its folder are part of browsing is a setting (off by default).
Videos play without sound; when a file has a sound track, a speaker icon at the
end of the playback controls says so (hover it for a note).

## Using it

| Action | Input |
| --- | --- |
| Next / previous file (loops, Explorer sort order) | Right / Left, D / A, PageDown / PageUp, mouse wheel tilt, mouse side buttons |
| First / last file | Home / End |
| Zoom one step (hold a key to keep zooming) | Mouse wheel, W / S, Up / Down, + / - |
| 100% | Q |
| Fit to window (an image that fits stays at 100%) | E |
| Fit to window ↔ 100% | Space |
| Scaling: Auto / Smooth / Pixel art / High quality | 1 / 2 / 3 / 4 |
| Pan | Drag |
| Move the window | Drag an image that fits, or middle-drag |
| Fullscreen on / off | F11, double-click |
| Play / pause animation | X |
| Step frames (hold to keep stepping) | Z / C |
| Seek (animations) | Click or drag the seek bar |
| Open a file | Ctrl+O |
| Copy image / copy path | Ctrl+C / Ctrl+Shift+C |
| Rename (Enter or Tab confirms, Esc cancels) | R |
| Move to Recycle Bin (asks first) | Delete |
| File properties | Alt+Enter |
| Show / hide the info bar | I |
| Close (also from fullscreen) | Esc, Ctrl+W |

Zoom keys and Q / E / Space change the zoom inside the window; whether the
window itself grows and shrinks with the image is a setting.

The **?** at the top of the Settings panel shows all of this on a keyboard,
with every key the viewer uses coloured by what it does and labelled.

![The keyboard shortcuts page](docs/screenshots/shortcuts.png)

The **info bar** shows the file name on top and, below it, the position in the
folder, the image size, the file size and the zoom, each in a fixed-width slot
so nothing jumps around while you browse. **Animations** get playback controls
above it: previous frame, play / pause, next frame, a seek bar and the frame
counter.

![An animated GIF with the playback controls above the info bar](docs/screenshots/animation.png)

**Rename** (R) opens a box near the bottom of the window with the name selected
up to the extension. Characters Windows does not allow in file names are
refused with a note.

![The rename box](docs/screenshots/rename.png)

**Right-click** for Open..., Open with, Show in Explorer, Copy path, Copy image,
Properties, Rename, Delete, the scaling method, Fullscreen, Settings and Exit.

## Settings

Settings in the right-click menu opens a panel in the middle of the viewer.
It has two tabs, Visual and Behaviour. Changes apply and save at once; Esc,
the × or a click outside closes it. The **?** next to the × opens the keyboard
shortcuts page, the bug icon beside it asks before opening a new GitHub issue
to report a bug, and **About** at the bottom opens the version and project
links; Esc, their × or a click outside goes back to Settings.
"Max window size" only matters while "Resize window on browse / zoom" is on,
and is dimmed otherwise. The scaling method is not in the panel: it is in the
right-click menu and on keys 1-4.

![The Settings panel in the light theme](docs/screenshots/settings.png)

| Setting | What it does |
| --- | --- |
| **Visual tab** | |
| Theme | Dark or Light. |
| Show info bar | The bar with the file name and details (also I). |
| Info bar below the image | A solid strip under the image instead of floating over it. |
| Info bar text size | 10-24 pt. |
| Info bar position | Left, centre or right of the window, for the floating bar (dimmed when the bar is below the image or hidden). |
| Playback controls | Frame buttons, seek bar and frame counter for animations. |
| **Behaviour tab** | |
| Resize window on browse / zoom | Off (default): the window only changes size when you resize it, and it reopens at the size you left it. On: the window fits each image and grows or shrinks as you zoom. |
| Max window size | The largest the window gets when it fits an image, in % of the screen. |
| Maximize goes full screen | The maximize button (and Win+Up, the window menu, dragging to the top) goes straight to fullscreen, and the restore button goes back to a window. There is no plain maximized state. |
| Only one window at a time | Opening another file shows it in the window that is already open instead of a new one. |
| Browse .webm files / Browse .mp4 files | Include these in the files you step through. |
| Ask before deleting | Confirm before Delete moves a file to the Recycle Bin. |
| Mouse wheel zoom step | How far one wheel notch or one zoom key press zooms. |
| Set as default viewer | Registers QuickView Lite for its image types and opens Windows' Default apps page. .webm and .mp4 are only added to the "Open with" list, never made default. |
| Settings file | Opens the INI file below in Notepad. |
| About | Version, project links and license. |

![The light theme](docs/screenshots/viewer-light.png)

### The settings file

Everything is stored in `QuickViewLite.ini`: next to the exe if a file with
that name exists there (portable mode), otherwise in `%AppData%\QuickViewLite\`.
The release zip comes with an empty `QuickViewLite.ini`, so it runs portable
wherever you unzip it; delete that file to keep settings in `%AppData%` instead.
A portable folder must be writable (not under Program Files) for settings to save.

```ini
[View]
Theme=Dark                  ; Dark | Light
Scaling=Auto                ; Auto | Linear | Nearest | Cubic  (Nearest suits pixel art)
ShowInfoBar=1
InfoBarFontSize=12          ; info bar text size in points
InfoBarDocked=0             ; 1 = solid strip below the image instead of floating over it
InfoBarAlign=Center         ; Left | Center | Right  (floating info bar)
ShowPlaybackControls=1      ; animations: previous frame, play/pause, next frame, seek bar, frame counter
ResizeWindowOnBrowseZoom=0  ; 1 = the window fits each image and follows the zoom; 0 = only you change its size
WindowMaxSizePercent=80     ; largest window, in % of the screen, when it fits an image (needs the line above = 1)
MaximizeIsFullscreen=0      ; 1 = maximize goes fullscreen and restore goes back to a window
SingleWindow=0              ; 1 = opening another file shows it in the window already open
IncludeWebm=0               ; 1 = .webm files are part of folder browsing
IncludeMp4=0                ; 1 = .mp4 files are part of folder browsing
DeleteWithoutConfirm=0      ; 1 = Delete skips the "Move to Recycle Bin?" prompt
WheelZoomSpeed=10           ; % per wheel notch or zoom key press
```

The window's size, position, and maximized and fullscreen state are saved on
exit. `QuickViewLite.exe --uninstall` removes the file associations.

## Next to the full QuickView

QuickView Lite uses its own names everywhere, so both can be installed and
running at the same time:

| | QuickView Lite |
| --- | --- |
| Program | `QuickViewLite.exe`, shown as "QuickView Lite" in Task Manager and "Open with" |
| Settings | `QuickViewLite.ini` in `%AppData%\QuickViewLite\` (or next to the exe) |
| File associations | `QuickViewLite.*` file types, `HKCU\Software\QuickViewLite`, Explorer entry "Open with QuickView Lite" |
| Windows and temp files | `QuickViewLite` window classes, kernel objects and temp file names |

Setting either one as the default viewer, or uninstalling its associations,
leaves the other's untouched.

## Building

Requirements: Visual Studio 2022 or later with the C++ workload, CMake 3.25+,
Ninja, and the `third_party/vcpkg` and `third_party/wuffs` submodules.

```powershell
git submodule update --init
cmake --preset Release
cmake --build out/build/Release
```

vcpkg builds the dependencies (libjpeg-turbo, libwebp, libavif + dav1d, libjxl,
libvpx, libwebm, libyuv, highway, zlib) as static libraries on the first configure.

The screenshots in `docs/screenshots` use generated sample images.

## License

GPL-3.0, as the original project. See [LICENSE](LICENSE).
