# FFmpeg Studio: native edition (C23 + raylib)

This is the native desktop edition of FFmpeg Studio. It runs without a browser, a Node server, or Electron. It looks and behaves like the web app: the same canvas, the same Inter/IBM Plex Mono fonts, the same lucide icons, dark and light themes, and the same terminal panel. It also covers every option in the `ffmpeg-tools` scripts.

The program is one binary with everything linked in statically: raylib, and FFmpeg 8.1 (LGPL build) with libwebp, libaom, dav1d, libjxl, OpenH264 and zlib, all built from pinned sources by `make deps`. `ldd` shows only libc and libm. Media import, thumbnails, the hover strips, playback and **Convert** run in-process. The video tools still start the `ffmpeg` program, and AI upscale, AI interpolation and Vectorize still start their own programs, until they move in-process too. Progress and the remaining stages are tracked in [`docs/static-build-plan.md`](docs/static-build-plan.md).

**Licence:** MIT (`LICENSE`). Bundled libraries and their notices: `THIRD_PARTY_LICENSES` (all permissive; FFmpeg is LGPL-2.1+, linked statically, and that file explains the relinking obligation).

## Dependencies

| | Arch Linux | Debian / Ubuntu |
|---|---|---|
| compiler + make | `base-devel` (gcc ≥ 13 or clang ≥ 18) | `build-essential` |
| raylib 5.x | `raylib` | not packaged on Debian. Run `make raylib`, which needs `git`, `libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libgl-dev` |
| build tools for `make deps` | `git cmake meson ninja nasm pkgconf` + a C++ compiler | `git cmake meson ninja-build nasm pkg-config g++` |
| optional: AI upscale | `realesrgan-ncnn-vulkan` (AUR) | [release binary](https://github.com/xinntao/Real-ESRGAN-ncnn-vulkan/releases) in `$PATH` |
| optional: AI interpolation | `rife-ncnn-vulkan` (AUR, `-bin`) | [release zip](https://github.com/nihui/rife-ncnn-vulkan/releases): binary + `rife-*` model folders next to it, in `$PATH` |
| optional: open folders | `xdg-utils` | `xdg-utils` |

FFmpeg itself is not needed: its engine is compiled into the binary (the video tools run the program itself as `ffmpeg-studio --ffmpeg …`). Vectorize uses our own tracer. Without Real-ESRGAN, **Upscale** uses the built-in engine (lanczos + mild sharpening). Without RIFE, **Interpolate** uses `minterpolate`.

## Build and run

Run these in the folder that holds this README and the `Makefile`:

```sh
make raylib        # only if your distro has no raylib package (vendors 5.5 into third_party/, static)
make deps          # once: static FFmpeg (LGPL) + webp/aom/dav1d/jxl/openh264/zlib into third_party/deps (~25 min, resumable)
make               # default build: NO terminal panel. -std=c23 (c2x on older compilers), -Wall -Wextra
make TERMINAL=1    # build WITH the in-app terminal panel (same as: make terminal)
./ffmpeg-studio                     # restores your last canvas
./ffmpeg-studio clip.mp4 *.png      # opens these files on the canvas
doas make install                   # symlink /usr/local/bin/ffs -> ./ffmpeg-studio (absolute path)
doas make uninstall                 # remove the symlink
make help                           # list all targets
```

### Terminal panel: opt-in build option

`make` builds without the terminal panel. It isn't just hidden: `src/terminal.c` isn't compiled, the panel takes no space, the Show/Hide terminal buttons, Ctrl+\` and the "Reference in terminal" actions are gone, and clicking a node only selects it. Jobs still run the same way, and the **jobs indicator** (see *Jobs* below) shows them in both builds. Under it, a small card reports:

* **when a job fails:** a red card with the error lines (for example ffmpeg's "Permission denied"). It stays until you dismiss it, and **Open log** opens the full output.
* **when a job finishes:** a short confirmation with how many outputs were added to the canvas.

All job output is written to `jobs.log` in the current project's folder (rewritten at each start; switching project switches the log).

`make TERMINAL=1` (or `make terminal`) builds the full terminal panel described below. Make can't take a `--terminal` flag (unknown long options are rejected), so the option is a variable. Switching between the two needs no `make clean`: the compiler flags are kept in `build/flags.stamp`, and any change rebuilds every object.

### Install (`ffs`)

`doas make install` creates a **symlink** `$(PREFIX)/bin/ffs` → the absolute path of `ffmpeg-studio` in this folder (`PREFIX ?= /usr/local`). Nothing is copied, so `ffs` always runs whichever variant you last built. Fonts and icons are compiled into the binary, so it works from any path. `install` doesn't build anything, so running it as root never leaves root-owned files in `build/`. Run `make` (or `make terminal`) first. `doas make uninstall` removes the link.

If `third_party/raylib/src/libraylib.a` exists, the Makefile uses it. Otherwise it uses `pkg-config raylib`.

To check that every preset works on your machine, run the self-test. It imports every image and video in a folder, then runs each preset through the same job queue the UI uses:

```sh
mkdir -p /tmp/ffs-test
HOME=/tmp/ffs-test XDG_CONFIG_HOME=/tmp/ffs-test/.config ./ffmpeg-studio --selftest ~/Videos/samples
# headless: xvfb-run -a env HOME=… XDG_CONFIG_HOME=… ./ffmpeg-studio --selftest DIR
```

The test creates its project folders in `$HOME/ffs-selftest-projects/` and reads and writes settings and recent projects in `$XDG_CONFIG_HOME/ffmpeg-studio`, so set **both** `HOME` and `XDG_CONFIG_HOME` to a temporary folder to keep it away from your real projects and settings. The test folder can also contain a `frames/` subfolder of images, which is used for the img2vid folder, resize-bundle and wired-sequence tests.

The test works in its own project folder (`selftest-<time>`). Besides every preset, it checks: media shelf likes and tags persisting to `shelf.txt`, one resize job per image of a bundle, wiring in reading order and Make video in wired order, a project save/load round trip (positions, wires, loop, speed), video resize, the watchdog (a stand-in `realesrgan-ncnn-vulkan` that hangs is killed and the ffmpeg fallback runs), the Real-ESRGAN frame pipeline for videos and the RIFE pipeline (both with stand-in binaries in a private folder, so your installed tools are not used for those two), Pause / Resume / Stop on a running job (checks the processes really are stopped), and the project model: outputs in the project folder, the shelf listing every image/video in it (a file in a subfolder is listed, one next to the folder is not), new / switch project (canvas, shelf and likes per project, recent first), exporting a copy of the project, renaming a project (folder + `.ffsproj`, likes kept), imported media copied into the project folder (`_2` on a name clash), an old `workspace=` setting turning into recent projects and being dropped, an existing folder of media becoming a project (only its `.ffsproj` is added, files keep their inode and mtime, media in subfolders is listed, dot folders are not, it goes to the top of the recents; a read-only folder is refused), creating a project by name under `$XDG_CONFIG_HOME/ffmpeg-studio` (reserved names like `settings.ini` and existing names are refused), the start-screen list including every project in that folder, stale recent entries whose folder is gone being dropped, the compact-list setting, and Delete folder (only inside the project folder: a file it references from outside, and the target of a symlink in it, survive; `/`, `$HOME` and non-project folders are refused). Exit code = number of failures.

## Files and folders

* Project: a folder that holds `<folder name>.ffsproj` (the canvas), `shelf.txt` (likes, tags, hidden items, generated outputs), `jobs.log`, the media you import (copied in) and every output of the presets run in it. **Create project** always makes `~/.config/ffmpeg-studio/<name>/` (or `$XDG_CONFIG_HOME/ffmpeg-studio/<name>/`). **Open project** can use any existing folder in place (nothing is moved). Presets and terminal commands run in, and write to, the current project's folder. There is no workspace folder any more.
* Settings: `~/.config/ffmpeg-studio/settings.ini`, which stores the theme, terminal visibility, navigation mode, minimap, loop default, shelf mode and whether the start-screen project list is compact. The start screen's **Empty canvas** button opens a canvas with no project: nothing is saved to the projects folder or the recent list, and added files stay where they are. An old `workspace=` key is read once: the project folders in it are added to the recent projects (newest first), then the key is dropped. Older `output…` keys are ignored.
* Projects list: `~/.config/ffmpeg-studio/recent.txt` (the last 16 opened `.ffsproj` paths, newest first; entries whose folder no longer exists are dropped on load). The start screen also lists every project found as a subfolder of `~/.config/ffmpeg-studio/`. Older versions' `session.txt` is no longer read.
* Thumbnails: `~/.cache/ffmpeg-studio/thumbs/`.

## Scripts and where they are in the app

Image presets appear in the bottom toolbar and the node mini-toolbar when images are selected. Video presets appear when videos are selected. Right-clicking a selection opens the same list as a menu.

| Script (`~/scripts/ffmpeg-tools`) | Where in the UI | Options in the UI (script defaults are preselected) |
|---|---|---|
| `img2vid` | Images → **Make video**. You can also right-click the canvas → *Video from folder…*, or use *Use every image in a folder…* in the popover | Frame-rate mode (`1/fps` per image, last file repeated, libx264 `veryslow` CRF 15, `yuv420p`, `+faststart`, `video_<fps>fps.mp4`) or slideshow mode (seconds per image). Images are ordered by canvas position (left to right) or by natural file name. Size can follow the first image, the largest image, or 1280 wide, with letterboxing. Mixed formats are converted to PNG first. CRF and preset are adjustable. **Interpolate to a higher frame rate** (target fps + profile) adds `minterpolate` |
| `vid2img` | Videos → **Extract frames** | *All frames*, *Unique frames* (mpdecimate's near-duplicate rule, done in-process because that filter is GPL-only; JPG at q2), or *Extract at N fps*. Output is PNG or JPG in `frames_<name>_<id>/%06d.<ext>`. *Add frames to canvas* is optional, with a cap of 2000 / 500 / 100 frames on the canvas. Every frame is always written to disk |
| `interpolate` | Videos → **Interpolate** | **Engine**: *minterpolate* (ffmpeg) or *RIFE* (AI, when `rife-ncnn-vulkan` is installed; model chips list the `rife-*` folders found, `rife-v4.6` preselected; v4 models reach any target fps, older ones double it; falls back to minterpolate if RIFE fails or stalls). Target fps (presets 30–240 or any value). Profiles ultra / high / medium / fast / blend use exactly the script's minterpolate strings and preset/CRF. *Motion estimation (advanced)* exposes mi_mode, mc_mode, me_mode, me, mb_size, search_param, vsbmc, scd, and scd_threshold. Encoder CRF and preset, *Copy audio* (`-c:a copy`), and *Overwrite existing* are available (by default, an existing output is skipped, like the script). A live filter preview shows the exact filter. Every minterpolate filter is written out in full, including `me=` and scene-change detection (`scd=fdiff:scd_threshold=`), so cuts are not smeared. Output goes to `<project>/<name>-interp-<fps>fps.mp4` (`-rife-` for RIFE) |
| `jv` | Select 2 or more videos → **Join** | Order by canvas position or by name. **Re-encode** (jv: concat filter, libx264 `medium` CRF 23, AAC 192k), **Stream copy** (concat demuxer, `-c copy`), or **Auto** (uses copy when codec, size, fps, and audio all match, and re-encodes otherwise). When clips differ in resolution or fps, they are scaled, padded, and fps-normalised to the first or largest clip and the first or highest fps. Silence (`anullsrc`) is added for clips with no audio. CRF, preset, and audio bitrate are adjustable. Output name works like `-o`, and Quiet like `-q` |
| `boomerang` | Videos → **Boomerang** | `reverse` + `concat`, libx264, `yuv420p` |
| `crossfade` | Videos → **Fade** | Fade duration (default 1 s). Fade in and fade out (at `duration − d`) can each be turned on or off. Audio is copied (`-c:a copy`), with an optional audio fade |
| `glf` | Videos → **Last frame** | `-ss <dur − 0.1> -update 1 -frames:v 1` to PNG, falling back to `-sseof` |
| `aspect` | Images or videos → **Aspect** | Presets 1:1, 3:4, 4:3, 9:16, 16:9, 21:9, or a custom W:H, plus a width × height in pixels. Center crop (pixel size is clamped to each item), done with ffmpeg instead of ImageMagick. Videos keep their audio |
| `upscale` | Images or videos → **Resize** | See *Resize* below |
| `img2c` | Images → **To C** | raylib `ExportImageAsCode` writes `<name>.h`, so no external binary is needed |
| vectorize | Images → **Vectorize** | Threshold, then the built-in tracer to SVG (no potrace) |
| free-form ffmpeg | **Terminal** panel (`make TERMINAL=1` builds only) | Click nodes to insert `{{0}}`, `{{1}}`, … and the reference chips show which file each one is. History is on ↑/↓. Any binary is allowed (no shell). New output files are added to the canvas. Use the stop button to cancel |

All jobs run in a background worker, one at a time, and you can queue more while one runs. The terminal streams stdout, with stderr in yellow. The node shows a progress bar parsed from `time=` / `frame=` (or, for frame pipelines, from the number of frames written).

Every chip, checkbox and button in these popovers has a floating tooltip (hover for half a second) that says what the option does; long ones wrap.

## Resize

Select one or more images and/or videos → **Resize**. Each item becomes **its own queued job** ("Resize 2/5"), so a bundle runs one image at a time, each with its own progress, and you can pause or stop any of them in the jobs panel. Items run in canvas order (or wire order when they are wired).

* **Direction**: **Up** or **Down**. **Scale**: **1.5×**, **2×**, **4×** or **6×** (width and height). Downscale always uses ffmpeg lanczos (high quality, no unsharp); videos stay even-sized.

* **Engine**
  * **Real-ESRGAN** (`realesrgan-ncnn-vulkan`, best quality): model *x4plus* (photos), *x4plus-anime* (illustrations) or *animevideov3* (2×/3×/4×, fast); tile size *Auto* (64 px tiles) or 32–256; **GPU** *Auto / 0 / 1* (`-g`); **TTA** (`-x`, off by default: ~8× slower). Auto uses 64 px tiles because Real-ESRGAN's own default picks 200–400 px tiles, and on an integrated GPU (tested: Radeon Renoir, RADV) one such tile runs long enough for the kernel to reset the GPU context (`context is lost … hard recovery`, `vkQueueSubmit failed -4`); the frames it writes after that are garbage. Any Vulkan error in the output discards the result and retries once with half the tile size and no TTA; other failures retry once with an 8-bit RGB copy. It never retries after a watchdog kill.
  * **ffmpeg lanczos**: `scale=…:flags=lanczos+accurate_rnd+full_chroma_int+full_chroma_inp,unsharp=5:5:0.5:5:5:0.0`, the best plain ffmpeg resize, with a mild sharpen.
  * **ffmpeg DNN** (shown only when your ffmpeg has `dnn_processing` and a model exists at `$FFSTUDIO_SR_MODEL` or `~/.config/ffmpeg-studio/models/espcn.pb`): ESPCN super-resolution through `dnn_processing` (TensorFlow backend; the scale is the model's own). If it fails, the lanczos fallback runs.
* **Watchdog** *60 s / 120 s / 300 s / Off*: if Real-ESRGAN (or RIFE) writes nothing and makes no progress for that long, it is killed and the ffmpeg fallback runs instead of hanging forever. The log names the Vulkan device Real-ESRGAN picked and warns when it is a software device (llvmpipe/lavapipe), which is what makes it crawl under Xvfb or without GPU drivers.
* **Real-ESRGAN scales**: the model runs at a native scale (x4plus and x4plus-anime are 4×; animevideov3 is 2×, 3× or 4×). A target that matches a native scale (2× or 4× on a model that has it) is used as-is. Other targets (1.5×, or 2× on an x4-only model, or 6×) use the nearest native scale at or above the target (4× when none is at or above, e.g. 6×), then ffmpeg lanczos to the exact size. The ffmpeg lanczos engine (and the fallback if Real-ESRGAN fails) goes straight to the exact size, with a mild unsharp on upscales only.
* **Videos**: frames are extracted at the source frame rate (`-fps_mode cfr`), scaled in one Real-ESRGAN run over the folder (then lanczos to the exact size if needed), then encoded back with the original fps and audio (`libx264 -crf 16 -preset slow`, audio copied or AAC). Without Real-ESRGAN (or if it fails), or when downscaling, the whole video is scaled by ffmpeg with the lanczos filter above. Temporary frames are deleted afterwards. Pick **animevideov3** for videos: the x4plus models measured ≈50 s per 320×240 frame on the ThinkPad's Radeon (Renoir) iGPU, so a 3 s clip takes about an hour (the popover warns about it).

## Convert

Select one or more images → **Convert** (toolbar, or right-click → *Convert*). Pick a format, then **Convert N images to X**. It runs as one job; the jobs panel shows progress per image.

* **In-process, no external programs.** Decoding, scaling, pixel-format conversion, the GIF palette and encoding all go through the linked libav* API (`avformat_open_input` → `avcodec` decode → `swscale` Lanczos → `avcodec` encode → `avformat` mux). DDS is written by ffmpeg-studio itself (uncompressed 32-bit BGRA), because libavcodec has no DDS encoder.
* **Only formats that work are offered.** At start-up (in the health check) each format's encoder and muxer are looked up through the API, then a 64×64 test picture with soft alpha is encoded with each one into a temporary folder. A format that fails is greyed out, and its tooltip says why (for example *needs the libaom-av1 encoder, which this libavcodec doesn't have*). `FFS_CONVERT_HIDE=avif,jxl` pretends formats are missing (for testing the UI).
* **Formats**: PNG, JPEG, WebP, AVIF, JPEG XL, GIF, TIFF, BMP, ICO; *More formats*: TGA, QOI, JPEG 2000, JPEG-LS, OpenEXR, Radiance HDR, PFM, PPM, PGM, PBM, PAM, SGI, PCX, XWD, DPX, Sun Raster, FITS, XBM, WBMP, DDS. WebP, AVIF (libaom, decoded by dav1d) and JPEG XL (libjxl) are built into the binary by `make deps`.
* **Options per format**: quality (JPEG, WebP, AVIF, JPEG XL, JPEG 2000), lossless (WebP, AVIF with libaom, JPEG XL, JPEG 2000), PNG compression, encoder effort (WebP / AVIF / JPEG XL), TIFF compression (LZW / Deflate / PackBits / none), EXR compression (ZIP16 / ZIP / RLE / none) and half float, RLE (TGA / SGI), GIF dithering, ICO size (16–256).
* **Transparency**: kept where the format has alpha (unless *Keep transparency* is off). Formats without alpha (JPEG, BMP, PPM, AVIF here, …) get the transparent pixels blended onto the **background** colour: white, black, grey or any hex colour, under *Size, background & metadata*.
* **Size**: original, 75 / 50 / 25 %, or fit inside 4096 / 2048 / 1024 / 512 / any px (fit only shrinks). ICO is always fitted inside the chosen icon size (max 256).
* **Metadata**: EXIF/XMP tags and the ICC profile are copied unless *Strip metadata* is on. EXIF orientation is applied to the pixels either way.
* **Depth**: 16-bit sources stay 16-bit for PNG/TIFF/PAM/SGI/DPX/FITS; float sources stay float for EXR/PFM/HDR.
* **Output**: `<project>/<name>.<ext>`, or `<name>_2.<ext>` if that exists; the file is written as `<name>.<ext>.part` and renamed when complete, so a failed conversion leaves nothing behind. Results are added to the canvas and the shelf. Animated output (GIF/WebP animations) is not made: each image becomes one still.

### Towards a single binary

Convert, import, thumbnails, playback and Vectorize run in-process; the video tools use the FFmpeg engine compiled into the binary; every codec is built in (WebP, AVIF and JPEG XL work everywhere). Grok Imagine uses the built-in libcurl + Mbed TLS (no `curl` program). Real-ESRGAN is built in too (ncnn; the binary runs itself as `ffmpeg-studio --realesrgan`); RIFE is built in the same way (`ffmpeg-studio --rife`). Their models are downloaded once, on first use, from pinned official URLs (Real-ESRGAN v0.2.5.0 release zip, 47 MB; rife-ncnn-vulkan 20221029 model folders, ~10 MB each), SHA-256 checked, into `~/.cache/ffmpeg-studio/models` (`$XDG_CACHE_HOME`); the job shows the download's progress and can be stopped, and offline it falls back to the ffmpeg engine. Models you already have are used instead (`$FFS_MODELS`, `~/.local/share/ffmpeg-studio/models`, next to the binary, or a realesrgan/rife-ncnn-vulkan package). `ffmpeg-studio --download-models [realesrgan] [rife-v4.6 …]` fetches them ahead of time; `FFS_NO_MODEL_DOWNLOAD=1` turns downloading off. `make release` builds the portable single file (any x86-64 Linux with glibc ≥ 2.28) in a manylinux_2_28 container with podman or docker: `release/ffmpeg-studio-<version>-linux-x86_64` plus its `.sha256` (details in [`docs/static-build-plan.md`](docs/static-build-plan.md)).

## Jobs

The **jobs indicator** at the top right shows the running job (spinner, name, %, *+N* queued, thin progress line). When idle it becomes a small list icon (red if the last job failed). Click it to open the **jobs panel**:

* every job: queued, running, paused, done, failed or stopped, with progress, elapsed time and the number of outputs;
* **Pause / Resume** (sends `SIGSTOP` / `SIGCONT` to the job's whole process group, so ffmpeg and Real-ESRGAN really stop using CPU/GPU) and **Stop** per job, plus **Stop all** and **Clear finished**;
* click a row to see the exact command and the last lines of its log.

## Wires (image sequences)

Wires connect images into a sequence that **Make video** follows.

* Select images, then press **W** (or the **Wire** button in the toolbar, or right-click → *Wire in reading order*): they are chained left→right, top→bottom. *Wire in click order* uses the order in which you Ctrl/Shift-clicked them.
* Or drag from the small handle on the right edge of an image onto another image.
* Each wired image shows its position as a numbered badge; connectors are drawn as arrows. Chains stay linear (no branches, no loops).
* Right-click → *Unwire* removes the selection's wires; *Select sequence* selects a whole chain.
* **Make video** preselects **Order: Wired sequence** whenever the selection has wires (several chains are joined in the order of their first image, left to right).

## Projects

A project is a folder that keeps its canvas (`<name>.ffsproj`: items, positions, per-item settings, wires, view), its media shelf data (`shelf.txt`: likes, tags, hidden items), its `jobs.log`, its imported media and all of its outputs.

**Create project** (Ctrl+N, or the button on the start screen) only asks for a name and creates `~/.config/ffmpeg-studio/<name>/<name>.ffsproj` (or under `$XDG_CONFIG_HOME`). Names that contain `/`, are `.` or `..`, start with a dot, or clash with an existing entry or a reserved file (`settings.ini`, `recent.txt`, `xai_key`, `shelf.txt`, `jobs.log`) are refused.

**Open project** (Enter or Ctrl+O on the start screen; *Open project…* in the project menu) is a folder browser. Navigate anywhere (Home, Desktop, Downloads, Pictures, Videos, and mount points that exist: `~/mnt`, `/mnt`, `/media/$USER`, `/run/media/$USER`; **Hidden** shows dot folders; the path field accepts a typed path). Each folder shows how many images/videos it holds and whether it is already a project; the footer shows the folder the button acts on (the selected one, or the one you're in), its media count including subfolders, and what will happen.

* **Use as project** on a plain folder makes it a project in place: `<folder name>.ffsproj` is created inside it and every image and video in it and its subfolders shows up on the shelf. Your files are never moved, renamed or deleted. A read-only folder is refused (the project file, likes and outputs are written into it).
* **Open project** on a folder that already has a `.ffsproj` opens it.

**Load media…** (Project menu, the shelf header, the empty canvas, Ctrl+O *while a project is open*, dropping files, or files on the command line) opens the built-in file browser (no external dialog). You can pick one or many image or video files from anywhere (Ctrl/Shift multi-select, All/Photos/Videos filters, thumbnails for photos). Each file is copied into the project folder in the background, with progress (a reflink when the filesystem supports it, so it's instant on btrfs/xfs; an existing name gets `_2`, `_3` …) and then added to the shelf and the canvas. Files already inside the project folder are used as they are. Drag-and-drop onto the canvas does the same. Ctrl+O on the start screen opens a project folder instead.

**Start screen** (shown at startup, or **Ctrl+Shift+O**; **Esc** / *Back to …* returns to the open project):

* **Create project…** and **Open project…**, as above.
* **Projects**: every recently opened project that still exists, plus every project found in `~/.config/ffmpeg-studio/`, newest first. **Cards** (the default) shows a thumbnail (its newest image), the date it was last saved, and its item count; **List** is a compact list of names with the path and date muted. The choice is saved as `start_compact=` in `settings.ini`. Click a project to open it. Its **⋯** menu has *Open project*, *Show in file manager* and *Delete project…*. Entries whose folder no longer exists disappear from the list on their own.

**Delete project** (⋯ on a project, or *Delete project…* in the project menu) asks first, showing the folder path and how many files (and how much space) it holds. **Cancel** or **Delete folder** (red): the latter permanently deletes the project folder and everything in it. It never goes outside the folder: symlinks are removed without touching their targets, other filesystems mounted inside are skipped, and media the canvas uses from elsewhere (e.g. a video in `~/Downloads`) stays. It refuses `/`, your home folder and its parents, and any folder that isn't a project (no `<name>.ffsproj` and not in the recent list), and it waits until no job is running.

**Project menu** (the button next to Settings): **Create project…** (Ctrl+N: name only), **Open project…** (the folder browser), **Recent projects…** (the start screen, Ctrl+Shift+O), **Rename project…** (renames the folder and its `.ffsproj`; items inside it, likes and tags come along; not while a job runs), **Load media…** (Ctrl+O: pick image or video files; they are copied into this project), **Save project** (Ctrl+S), **Export a copy…** (Ctrl+Shift+S), **Delete project…**, and **Switch to** the recent projects. The current project is saved automatically when you switch or quit. A job keeps writing to the project it was started in, even if you switch while it runs.

`ffs path/to/<name>/<name>.ffsproj` opens that project directly. Media files given on the command line (or dropped on the start screen) are added to the project you open or create. The window title shows the project name.

A `.ffsproj` is plain text:

```
ffsproj 1
view <offset-x> <offset-y> <zoom>
node <id> <x> <y> <is-output 0|1> <loop -1|0|1> <speed> <path>
wire <from-id> <to-id>
```

Paths inside the project's folder are stored relative, so a project folder can be moved with its media. Missing files are skipped with a notice. Saving writes a temporary file and renames it, so a crash never leaves a half-written project.

## Media shelf

The shelf lists every image and video in the current project's folder, including subfolders (e.g. `frames_*` from vid2img) and files you copy in yourself, newest first. Folders starting with a dot and symlinked folders are skipped. It updates as jobs finish, and every 2 s while it is visible it checks the folders' modification times and rescans when something changed (⋯ → Rescan forces it). Files outside the project folder are not shown. It has two modes, and the last one you used is remembered (`shelf=` and `gallery=` in `settings.ini`):

* **Docked panel**: the gallery button at the top left of the canvas opens a narrow **Media** strip. Videos have a camera badge, liked items a heart, and items already on the canvas a dot. Click a thumbnail to select it on the canvas (or add it at the centre of the view); drag it to drop it where you want. ⤢ in its header (or a double-click on the header, or **G**) expands it to the full-window gallery.
* **Full-window gallery** (**G**, or ⤢ on the panel; **Esc** or ← goes back to the canvas): a masonry grid like Grok Imagine. Items keep their aspect ratio, sit 2 px apart with thin borders on a dark background, and videos play a strip of frames on hover. The toolbar has:
  * left: docked panel, search, back;
  * filter chips **All · Videos · Photos · Liked** followed by one chip per **tag** (the most used ones; the rest are under **+N**). Type, Liked and tags combine: tags are AND-ed, and **All** clears everything;
  * **⋯**: Rescan, Open project folder, Show hidden items, Docked panel;
  * right: **View** (columns: Auto ≈ 170 px tiles, or 2–10), **Select**, and search.

  **Search** (the search icon, `/` or Ctrl+F) matches file names and tags; every word has to match, and `#word` matches only tags that start with *word*. Hovering an item shows its name and tags, a ♥ like toggle, and a 🏷 button that opens the tag editor. In the tag editor you tick or untick existing tags, or type a new one and press Enter.

  **Select** mode (Shift-click selects a range, Ctrl+A selects every item shown) opens a bar with **Add to canvas**, **Upscale** (opens the Upscale popover for the selection; images or videos, not mixed), **Make video** (images), **Like/Unlike**, **Tags…** (the same editor for all selected items: ✓ all have the tag, – some do; clicking adds it to all or removes it from all), and **Hide** (hides items from the shelf, the files stay on disk; *⋯ → Show hidden items* lets you unhide them).

  Click an item (outside Select mode) to place it on the canvas or select it there, and the gallery closes. You can also drag it, and the canvas shows through while you drag.
* Likes, tags and hidden items are stored in the project's `shelf.txt`: lines of `like<TAB>path`, `hide<TAB>path`, `tag<TAB>name<TAB>path` and `out<TAB>path` (files a job generated), with paths relative to the project folder. Tags are lower case, up to 23 characters, and up to 8 per item.
* Thumbnails and hover strips are cached in `$XDG_CACHE_HOME/ffmpeg-studio/thumbs/` (default `~/.cache/…`), keyed by path, size and mtime, so the gallery reopens instantly. Textures far off-screen are freed when there are many items. The shelf shows at most 2000 items.

## Generate with Grok Imagine (xAI API)

The **Generate** panel (the ✨ button next to Settings and Save at the bottom left, or **I**) docks on the right and creates images and videos with xAI's Grok Imagine API. Requests run as normal jobs: you get progress, pause and cancel in the Jobs panel, and the results land in the project folder, on the canvas, and on the shelf with the tag **grok**. Each result gets a `<file>.json` sidecar with the prompt, model, every parameter, the source/reference paths, the request id and the cost. Select a result and click **Reuse prompt & settings** to load it back into the panel.

**API key.** Create one at console.x.ai → API keys, then use **Settings → xAI API key…** or the key button in the panel header. Paste it into the masked field and click **Save key**. It is stored in `~/.config/ffmpeg-studio/xai_key` (mode 600). The environment variable `XAI_API_KEY`, if set, takes priority. Requests go through the libcurl + Mbed TLS built into the binary, so the key stays in memory (it is wiped after each request and never follows a redirect). It never appears on a command line, in a temp file, in the job log or in sidecars. Builds made without the `curl` step of `make deps` fall back to the `curl` program, with the key in a private `-K` file in a mode-700 temp folder deleted after each request.

**What it can do** (what the API supports as of November 2026; options a model doesn't support are greyed out, with a tooltip):

| | Image 2.0 / Image 1.0 | Video 1.5 | Video 1.5 Lite | Video 1.0 |
|---|---|---|---|---|
| text → image / video | ✓ 1–10 images | ✓ | ✓ | ✓ |
| source images (edit / combine) | up to 5 / 1, named `<IMAGE_0>`… in the prompt | — | — | — |
| start frame (image-to-video) | — | ✓ | ✓ | ✓ |
| end frame, keyframes (up to 4, 1/3 s grid) | — | ✓ | — | — |
| reference images | — | up to 14 | — | up to 7 (then max 10 s) |
| preset voices (`<AUDIO_0>`…) | — | up to 3 | — | — |
| duration | — | 1–15 s slider | 1–15 s | 1–15 s |
| resolution | 1k, 2k | 480p, 720p, 1080p (720p with references, voices, end frame or keyframes) | up to 1080p | 480p, 720p |
| aspect ratio | 16 ratios, 21:9 and 5:2 on 2.0 only | 9 ratios; with a start frame it follows the image | | |
| quality (low / medium) | 2.0 only | | | |
| generated audio on/off | | ✓ | ✓ | ✓ |
| edit a clip (≤ 8.7 s) / extend a clip (+2–10 s) | | | | ✓ (the API only does this on 1.0) |

* Fill the slots by dragging items from the shelf or canvas onto them, or by selecting nodes and clicking **+**, or with **Generate from these (Grok)** in the selection menu. Images in other formats are converted to JPEG; a video in a frame slot gives its last frame (start/reference) or its first frame (end). Images up to 10 MB are sent inline as base64 data URIs.
* **Takes** (1–4) start several video requests at once; **Images** (1–10) is the image `n`.
* Cancelling a video stops polling and downloading. xAI has no cancel endpoint, so a video that already started still renders (and is billed) on their side.
* Videos are polled every 5 s for up to 30 minutes. The job worker runs one job at a time, so a polling video holds back jobs queued after it.
* Not offered: deferred image requests, the Files API / storage options and custom voice cloning. The 1.5k image resolution isn't offered either.
* Tests: `FFS_XAI_BASE` (API base URL), `FFS_XAI_POLL` and `FFS_XAI_TIMEOUT` (seconds) point the app at a mock server; the selftest runs its own on 127.0.0.1 (`FFS_SELFTEST_ONLY=imagine` runs only those tests).

Docs: [image generation](https://docs.x.ai/developers/model-capabilities/images/generation), [multi-image editing](https://docs.x.ai/developers/model-capabilities/images/multi-image-editing), [video overview](https://docs.x.ai/developers/model-capabilities/video/overview), [reference-to-video](https://docs.x.ai/developers/model-capabilities/video/reference-to-video), [REST: images](https://docs.x.ai/developers/rest-api-reference/inference/images), [REST: videos](https://docs.x.ai/developers/rest-api-reference/inference/videos).

## How the TODO items were handled

* **img2video menu with interpolation**: the *Make video* popover, described above.
* **Join edge cases**: re-encode, stream copy, or auto mode, with resolution, fps, and audio normalisation.
* **Full control of interpolation**: the advanced section in the *Interpolate* popover.
* **ThinkPad middle-click pan**: Settings → *Canvas navigation* has three modes:
  * *Auto*: a mouse wheel zooms, and horizontal scroll switches to panning.
  * *Mouse*: the wheel always zooms.
  * *Trackpoint*: scrolling pans and Ctrl+scroll zooms.

  Middle-drag and Space+left-drag pan in every mode. A short trackpoint or touchpad tap is also detected reliably, because the app catches presses that end within a single frame. Why the original bug happens: libinput turns *middle button + TrackPoint movement* into scroll events, so the app never sees a middle-drag. Trackpoint mode makes that scrolling pan the canvas, so it feels the same as middle-dragging with a mouse. If you want real middle-drag events instead, turn off on-button scrolling:
  ```sh
  xinput list | grep -i trackpoint
  xinput set-prop "TPPS/2 Elan TrackPoint" "libinput Scroll Method Enabled" 0 0 0
  ```
* **Show terminal at the top right**: the button appears only while the panel is hidden, so it can never overlap the panel's *Hide terminal* button.
* **Load media…** is available from the Project menu, the shelf header, the empty-state card, a right-click on the canvas, Ctrl+O, or drag-and-drop.

## Video playback, speed, frame step and Loop

Select a video to show its controls: play/pause, **step back / step forward one frame** (also `,` and `.`), the seek bar, the **speed** pill (0.25×, 0.5×, 0.75×, 1×, 1.25×, 1.5×, 2×, 3×, 4×; click for faster, right-click for slower, or `[` / `]`), and a **Loop** button (the ↻ icon at the right). Speed and Loop are per video and are saved with the project. When Loop is lit, the video jumps back to the start when it ends and keeps playing. You can change it while the video plays. **Settings → Loop videos** sets the default for every video that you haven't toggled yourself. It's saved as `loop_videos=` in `~/.config/ffmpeg-studio/settings.ini`. Per-video choices are saved with the project.

## Shortcuts

| Key | Action |
|---|---|
| Ctrl+N | Create project (name only; saved in `~/.config/ffmpeg-studio/<name>/`) |
| Ctrl+O | In a project: Load media… (built-in file browser: Ctrl/Shift multi-select, Photos/Videos filters, double-click). On the start screen: Open project |
| Enter (start screen) | Open project (folder browser) |
| Ctrl+S / Ctrl+Shift+S | Save project / Export a copy |
| Ctrl+Shift+O | Start screen: create / open project, project list |
| G | Media gallery (full window) ⇄ canvas; Esc goes back |
| I | Show or hide the Generate (Grok Imagine) panel |
| Ctrl+Enter (prompt) | Generate |
| / or Ctrl+F (gallery) | Search names and #tags |
| W | Wire the selected images in reading order |
| , / . | Previous frame / next frame (selected video) |
| [ / ] | Slower / faster (selected video) |
| Ctrl+click or Shift+click | Add to / remove from the selection |
| Ctrl+A / Esc | Select all / deselect (also closes menus) |
| Delete / Backspace | Remove selected nodes from the canvas (files are kept) |
| F | Fit view |
| + / − , arrows | Zoom, pan |
| Ctrl+` | Show or hide the terminal (`make TERMINAL=1` builds) |
| Ctrl+C (terminal) | Copy the selected terminal lines |
| F11 | Fullscreen |
| Ctrl+Q | Quit |

## Implementation notes

* `src/`: `main.c` (loop and settings), `ui.c` (immediate-mode widgets styled after the web components; raygui is not used), `draw.c` (theme from `index.css`, fonts, icons, rounded rects), `canvas.c` (React-Flow-like canvas, minimap, and a rounded-clip shader), `media.c` (probe and thumbnail threads, plus a muted video player, all through `av.c`, in-process), `jobs.c` + `proc.c` (worker thread, `posix_spawnp`, progress; `ffmpeg` runs as this binary's built-in engine), `presets.c` (each script ported 1:1, plus the frame pipelines for Real-ESRGAN/RIFE), `terminal.c`, `menus.c` (toolbar, popovers, context menus), `jobsui.c` (jobs indicator and panel), `shelf.c` (media shelf: docked panel and full-window gallery, likes, tags), `project.c` (project folders, .ffsproj, recent list, project menu), `start.c` (start screen), `browser.c` (file picker, import/export project), `imagine.c` (xAI requests through `http.c` / built-in libcurl, base64, a small JSON reader, sidecars), `vectorize.c` (our own bitmap-to-SVG tracer), `convert.c` (Convert: libav* in-process, format detection, own DDS writer), `genpanel.c` (Generate panel and API key dialog), and `selftest.c` (with a mock xAI server).
* Assets are embedded at build time by `tools/bin2c.c`: subset Inter and IBM Plex Mono (OFL), a lucide 1.17 icon atlas (ISC) regenerated by `tools/gen_icons.py`, and the window / taskbar icon (the Nerd Fonts glyph `nf-linux-ffmpeg` / `linux-ffmpeg`, U+F384, from Font Logos, Unlicense; rasterized by `tools/gen_app_icon.py`). There is no system tray; `SetWindowIcon` is what the bar shows.
* When idle, the app sleeps on input events (`EnableEventWaiting`) and uses about 0% CPU. It renders continuously only while something animates or a job is running.

## Known gaps

* ffmpeg DNN super-resolution needs an ffmpeg built with a DNN backend (TensorFlow / OpenVINO / LibTorch); Arch's `ffmpeg` has none, so the chip stays hidden there.
* No HiDPI scaling yet. The UI is drawn at 1× logical pixels.
* Video previews are muted, like the web `<video muted>`.
* The dark/light theme follows the setting, not the desktop theme.
* Wayland runs through XWayland, using raylib's default GLFW X11 backend.
