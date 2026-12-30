# Mupen64Plus-pirry — source code

Source code of **Mupen64Plus-pirry**, a Nintendo 64 libretro core tuned for
R36S-class handhelds (RK3326: Cortex-A35 CPU, Mali-G31 GPU).

**Ready-to-use builds, installer and the list of tested games:**
https://github.com/pirrypirrypirry/Mupen64Plus-pirry-release

If you just want to play, you don't need anything from this repository.

## What this is

The tree is based on [mupen64plus-pow2](https://github.com/beebono/mupen64plus-pow2)
by beebono: the libretro core built from Mupen64Plus-Next, with the
[dento](https://github.com/beebono/mupen64plus-core-dento) core, the
[foir](https://github.com/beebono/mupen64plus-rdp-foir) software RDP and the
[arMLEt](https://github.com/beebono/mupen64plus-rsp-armlet) RSP.

On top of that:

- **GLideN64 on Vulkan** at 640x480 (`mupen64plus-video-gliden64`, `vkdeps`).
  The graphics plugin and the Vulkan calls run on their own threads.
- **CPU timing step per game** in quarter steps, stored in the core's game
  database (`mupen64plus-core/data`).
- Speed work and fixes in the ARM64 dynarec, the RSP microcode handlers and
  the video plugin.

## Where to look

| Folder | What's in it |
|---|---|
| `libretro/` | the libretro front end, frame pacing, frame skip, timing step |
| `mupen64plus-core/` | the emulator core and the ARM64 dynarec |
| `mupen64plus-video-gliden64/` | GLideN64, `src/Graphics/VulkanContext` is the Vulkan part |
| `mupen64plus-rsp-armlet/` | the RSP with native graphics microcode |
| `mupen64plus-rdp-foir/` | the software renderer |
| `vkdeps/` | connects the Vulkan path to RetroArch |
| `custom/` | glue code between the core and the plugins |

## Building

The core is an **aarch64 Linux** library. The release is cross-compiled with
GCC 13 against a Debian 13 (trixie) arm64 sysroot and needs **glibc 2.38 or
newer** on the handheld.

```bash
make platform=unix ARCH=aarch64 HAVE_GLIDEN64=1 \
     CC="aarch64-linux-gnu-gcc --sysroot=/path/to/sysroot -mcpu=cortex-a35" \
     CXX="aarch64-linux-gnu-g++ --sysroot=/path/to/sysroot -mcpu=cortex-a35" \
     AR=aarch64-linux-gnu-gcc-ar -j$(nproc)
```

When building on the arm64 machine itself, leave out `CC`, `CXX` and `AR` and
pass `-mcpu=cortex-a35` through `CFLAGS`.

The result is `mupen64plus_pow2_libretro.so`. The release installs it under the
name Mupen64Plus-pirry.

The release build also uses LTO and a profile from real gameplay
(`-fprofile-generate`, play a few games, then `-fprofile-use -flto`). The core
works without that, it is just a bit slower.

## Credits

- beebono for mupen64plus-pow2, dento, foir and arMLEt
- the Mupen64Plus team and m4xw for Mupen64Plus-Next
- gonetz and everyone who worked on GLideN64
- Themaister for parallel-rsp
- the libretro team

## License

GPL, see `LICENSE` and the license files in the subfolders.
