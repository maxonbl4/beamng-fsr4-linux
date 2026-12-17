# beamng-fsr4-linux

AMD FSR 4 (the ML upscaler) in the **native Linux build of BeamNG.drive**, through the game's DLSS option. No Proton, no Wine.

> **Unofficial project.** Not affiliated with, endorsed by or supported by AMD, NVIDIA or BeamNG GmbH.
> Experimental: tested on one machine so far. Use at your own risk.

## How it works

1. The native Linux build of BeamNG.drive asks the NVIDIA driver component `libnvidia-ngx.so.1` whether DLSS is available. On a Radeon it isn't there, so the game only offers FSR 3.
2. This project provides its own `libnvidia-ngx.so.1` (a fake NGX core). The game sees DLSS, and every frame it sends to "DLSS" goes to FSR 4 instead.
3. FSR 4 itself is AMD's official signed Vulkan DLL from the FSR SDK 2.4 (`amd_fidelityfx_upscaler_vk.dll`). A small PE loader runs it inside the Linux process: its Windows imports are mapped to our own implementations, and Vulkan calls go through Microsoft-x64-ABI wrappers. The DLL is used as a black box, only through AMD's public FidelityFX API, and is not modified.
4. A tiny Vulkan layer turns on the device features FSR 4 needs (cooperative matrix, float8 and a few others) on the game's `VkDevice`.
5. If FSR 4 fails to start, a plain bilinear stretch keeps the picture alive instead of a black screen.

## Requirements

- BeamNG.drive, **native Linux build** from Steam (tested: 0.40.6.0)
- AMD Radeon **RX 9000 series (RDNA 4)**. Tested only on an RX 9060 XT 16 GB. RDNA 3 and RDNA 2 are not supported yet (see Roadmap).
- Mesa RADV with `VK_KHR_cooperative_matrix` and `VK_EXT_shader_float8` (tested: Mesa 26.3.2)
- Build tools: `git`, `g++` (C++17), `python3`, `glslangValidator`, `sha256sum`
  - Arch: `sudo pacman -S --needed base-devel git python glslang`
- Internet access for the first build

## Install

```sh
git clone https://github.com/maxonbl4/beamng-fsr4-linux.git
cd beamng-fsr4-linux
./build.sh
```

`build.sh` downloads two things into `third_party/` from their official repositories:

- [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) (Khronos)
- [AMD FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) 2.4.0, pinned to a fixed commit. The DLL is checked against a known SHA-256.

**The AMD files are not part of this repository and are not redistributed by it.** They come straight from AMD and stay under AMD's license, which you can read in `third_party/FidelityFX-SDK/Kits/FidelityFX/docs/license.md` after the build. Read it before using them.

Then in Steam: **BeamNG.drive → Properties → Launch Options**:

```
/full/path/to/beamng-fsr4-linux/run-beamng.sh %command%
```

Other wrappers go in front of it, for example:

```
gamemoderun /full/path/to/beamng-fsr4-linux/run-beamng.sh %command%
```

Start the game and pick **DLSS** in the game's upscaler setting. DLSS = FSR 4 now.

Don't move the folder after building: the Vulkan layer manifest and the DLL path are stored as absolute paths. If you move it, run `./build.sh` again.

## Settings

`fsr4ngx.conf` is created on the first run. Changes apply within a second, no restart needed:

```
# RCAS sharpening, 0 = off .. 1 = max
sharpness = 0.3
```

Environment variables (put them in the launch options before the script):

| Variable | Effect |
|---|---|
| `FSR4NGX_MODE=passthrough` | bilinear stretch only, no FSR 4 |
| `FSR4NGX_MODE=log` | only log what the game sends, no GPU work |
| `FSR4NGX_LAYER=0` | don't load the Vulkan feature layer |
| `FSR4NGX_DEBUG_VIEW=1` | FSR's debug visualization |
| `FSR4NGX_JITTER_SIGN=-1` | flip jitter if the image shimmers or smears badly |

Log: `logs/ngx.log`.

## Results

RX 9060 XT 16 GB, 2560×1440, render scale 67%, same scene with traffic:

| Upscaler | FPS |
|---|---|
| FSR 3 (built into the game) | 63 |
| **FSR 4 (this project)** | **61** |

FSR 4 costs about 2 fps here and gives visibly cleaner power lines, fences and other thin geometry in motion.

## Known issues

- **HDR:** during testing the picture was overexposed with the game's HDR on. Not investigated yet. If you see it, try with HDR off and please open an issue.
- Tested on one GPU, one Mesa version and one game version. Other setups may break. Issues with your GPU, Mesa version and `logs/ngx.log` are welcome.

## Test tools

`build.sh` also builds a few tools into `build/`:

- `fsr4probe <dll> [--gpu]`: does AMD's DLL load and create an upscale context on this GPU?
- `fsr4run <dll>`: runs FSR 4 on synthetic frames and compares it with a supersampled reference
- `ngxtest`: drives the fake NGX core the same way BeamNG does

The DLL path is in `build/fsr4_dll_path.txt`.

## Roadmap

- Experimental **RDNA 3** support, then **RDNA 2** (AMD's own FSR SDK 2.4 already runs FSR 4.1 on RX 7000 and RX 6000, so the DLL itself can do it). I don't own these cards, so testers are needed: if you have one, watch the issues.

## Legal

- This repository contains only original code, under the MIT license (see `LICENSE`).
- It does not include or redistribute any files from AMD or NVIDIA. The NGX interface is written from scratch; no NVIDIA SDK headers are used.
- AMD's FSR SDK is downloaded by `build.sh` directly from AMD's official GitHub repository and is covered by AMD's license.
- AMD, Radeon and FSR are trademarks of Advanced Micro Devices, Inc. NVIDIA and DLSS are trademarks of NVIDIA Corporation. BeamNG.drive is a trademark of BeamNG GmbH. They are named here only to describe compatibility.
