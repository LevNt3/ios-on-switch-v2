<!-- rumdl-disable MD033 MD041 -->
<a id="readme-top"></a>

<div align="center">
  <a href="https://github.com/brunostjohn/ios-on-switch-lmao">
    <img src=".github/logo.svg" alt="ios-on-switch-lmao logo" width="96" height="96">
  </a>

  <h3 align="center">ios-on-switch-lmao (Switch V2 fork)</h3>

  <p align="center">
    iPadOS natively on a Nintendo Switch V2 (Mariko / iowa), built on Linux + macOS GitHub Actions.
    <br />
    <a href="https://ios-on-switch-lmao.brunostjohn.com"><strong>Read the upstream docs »</strong></a>
    <br />
    <br />
    <a href="https://ios-on-switch-lmao.brunostjohn.com/installation">Installation</a>
    &middot;
    <a href="https://ios-on-switch-lmao.brunostjohn.com/what-works">What works</a>
    &middot;
    <a href="https://ios-on-switch-lmao.brunostjohn.com/how-it-works">How it works</a>
  </p>
</div>

<details>
  <summary>Table of Contents</summary>
  <ol>
    <li><a href="#about-the-project">About the project</a></li>
    <li><a href="#switch-v2-hardware-differences-and-patches">Switch V2 hardware differences and patches</a></li>
    <li><a href="#building-for-switch-v2">Building for Switch V2</a></li>
    <li><a href="#microsd-card-setup">microSD card setup</a></li>
    <li><a href="#contributing">Contributing</a></li>
    <li><a href="#license">License</a></li>
    <li><a href="#acknowledgments">Acknowledgments</a></li>
  </ol>
</details>

## About the project

> [!CAUTION]
> **Read this before you do anything.**
>
> - There is no warranty. If you break your console, that is your fault.
> - Upstream supports the Nintendo Switch OLED (`aula`, `sku=3`) exclusively. This fork adapts the iPadOS 17.7.11
>   (`21H461`) boot chain for the standard Nintendo Switch V2 (Mariko / `iowa`, `sku=1`).
> - Do not contact upstream ([brunostjohn/ios-on-switch-lmao](https://github.com/brunostjohn/ios-on-switch-lmao)) for
>   help with this fork.

This fork boots Apple's XNU kernel and iPadOS 17.7.11 (`21H461`) natively on a Nintendo Switch V2 from Hekate.
Instead of requiring an Apple Silicon Mac with Xcode to recompile XNU and assemble APFS containers, it combines
upstream's prebuilt release binaries, a one-time `macos-15` GitHub Actions job
(`.github/workflows/build-v2-baseline.yml`) that produces `IOS17.SII.*` and the `launchd` / `installd` catalog, and
Linux-side binary patching and `bl33.bin` staging (`tools/v2_linux_build.sh`).

Upstream's documentation covers general XNU and driver architecture on Switch OLED:
[what works](https://ios-on-switch-lmao.brunostjohn.com/what-works) and
[how it works](https://ios-on-switch-lmao.brunostjohn.com/how-it-works).

<p align="right">(<a href="#readme-top">back to top</a>)</p>

## Switch V2 hardware differences and patches

Upstream targets the Switch OLED (`aula`, `sku=3`), which has a MIPI DCS OLED display and 64 GB of eMMC. The Switch V2
(Mariko / `iowa`, `sku=1`) pairs an LCD panel driven by Tegra `PWM0` with 32 GB of eMMC, while sharing the same `PWM`
clock and reset controller with the cooling fan on `PWM1`.

To boot the prebuilt release `kernel.macho` on V2 hardware without recompiling XNU on a Mac, `tools/patch_kernel_v2.py`
applies two binary patches:

- Driving the LCD backlight from `drivers/SwitchBrightness/TegraPanel.cpp`: `_tegra_panel_set_brightness` writes the
  level to `PWM0`, and `_tegra_panel_boot_brightness` reads back the level Hekate left there.
  `_tegra_panel_power_off` and `_tegra_panel_power_on` send OLED commands this panel does not understand, so they are
  patched to `mov w0, #0; ret` and the backlight stays on until the console powers off.
- Preserving the V2 LCD backlight in `SwitchThermal::fanPowerOn()` (`drivers/SwitchPower/SwitchThermal.cpp`): writing
  `RST_DEV_L_SET` (`CAR +0x300`) or `CLK_ENB_L_CLR` (`CAR +0x324`) resets the shared PWM controller and kills `PWM0`.
  The patcher NOPs both stores while leaving `CLK_SOURCE_PWM`, `CLK_ENB_L_SET`, and `RST_DEV_L_CLR` intact for `PWM1`.

During Linux packaging, `tools/v2_linux_build.sh` also makes three board-level changes:

- Patches a working copy of `boot/u-boot-script.txt` to allow `sku=1` alongside `sku=3` and raise the FDT buffer size
  to `0x38000` (224 KiB) so Switchroot's `iowa.dtb` (`198,581` bytes) fits.
- Preserves `"nintendo,aula"` in the generated Apple Device Tree so `switch_idle_board()` stays active in the prebuilt
  XNU kernel.
- Writes `switch-no-sleep=1` to `bootargs.txt`. Leave it there: suspend panics on any panel but the OLED's.

The source tree is newer than the kernel these steps boot. Upstream's last published `release-assets` are from
27 November 2026, and their kernel only fits the loader and overlay manifest of that time, so the script and the
baseline workflow take those from the commit in `tools/v2_release_base.txt`. Newer kernel and driver changes, including
the source versions of the two patches above, need a kernel built on a Mac. When you move to newer release assets,
update that commit with them.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

## Building for Switch V2

You need a Linux host with `python3`, `clang`, `ld.lld`, `llvm-objcopy`, `llvm-readelf`, and `lz4` installed, plus
GitHub Actions enabled on your fork for the baseline APFS job.

### 1. Stage Linux inputs

Run `tools/fetch_v2_inputs.py` to download and verify the iPadOS 17.7.11 (`21H461`) IPSW payloads, Switchroot's
`iowa.dtb` (extracted from `nx-plat.dtimg`), a Linux `lzfse` decoder, and upstream's prebuilt `release-assets`:

```bash
python3 tools/fetch_v2_inputs.py
```

This populates `./build-inputs/release-inputs/`, `./build-inputs/sd-base/`, `./build-inputs/ipsw-21H461/`, and
`./build-inputs/iowa.dtb`. Pulling CI `release-assets` requires an authenticated `gh` session or `GITHUB_TOKEN`; you
can also pass `--allow-missing-release` and later supply `--release-dir` pointing at the downloaded
`ios17-release-assets` workflow artifact.

### 2. Build the APFS baseline and launchd catalog on GitHub Actions

Run the `.github/workflows/build-v2-baseline.yml` workflow via `workflow_dispatch` on a `macos-15` runner. It sets
`--//deploy:boot_package=//boot:baseline_package` so `//:image` and `//install:packed_image` compose and pack the
APFS image without touching `bl33.bin` or recompiling XNU, and uploads three artifacts:

- `ios17-sii-baseline`: `switchroot/ios/IOS17.SII.001` through `IOS17.SII.003`, `bootloader/ini/ios.ini`,
  `bootloader/res/icon_ios_hue.bmp`, and `bootloader/payloads/install-ios.bin`.
- `ios17-launchd-and-installd`: `launchd.plist`, `launchd.plist.sig`, `launchd.trustcache`, `launchd.sha256`, and
  `installd` built for `21H461`.
- `ios17-release-assets`: the verified prebuilt archive bundle (`SHA256SUMS`, `image-inputs.tar`, `sd.zip`).

The artifacts contain Apple's files, and anyone can download the artifacts of a public repository. They expire after a
day; download them as soon as the run finishes, then delete them from the run's page.

Download `ios17-launchd-and-installd` into `./build-inputs/launchd-dir/`.

### 3. Build the V2 `bl33.bin` on Linux

Assemble the patched XNU kernel window, Apple Device Tree, trust caches, and Switch V2 `bl33.bin`:

```bash
./tools/v2_linux_build.sh \
  --release-inputs ./build-inputs/release-inputs \
  --ipsw-dir ./build-inputs/ipsw-21H461 \
  --iowa-dtb ./build-inputs/iowa.dtb \
  --launchd-dir ./build-inputs/launchd-dir \
  --out ./out/v2-linux
```

This writes `./out/v2-linux/switchroot/ios/bl33.bin` and `./out/v2-linux/switchroot/ios/bootargs.txt`.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

## microSD card setup

The card must use a hybrid MBR + GPT partition layout:

1. Create a first FAT32 partition with at least 27 GB of free space (`IOS17.SII.001` through `IOS17.SII.003` are split
   below FAT32's 4 GiB file limit).
2. Create a second partition of at least 16.9 GiB for the iOS APFS container (`install-ios.bin` resizes the composed
   image to fit this partition).
3. Copy `bootloader/` and `switchroot/` from the `ios17-sii-baseline` artifact to the root of the FAT32 partition.
4. In Hekate, launch `Payloads` -> `install-ios.bin` (`bootloader/payloads/install-ios.bin`) to flash `IOS17.SII.*`
   to the APFS partition.
5. After flashing, copy `./out/v2-linux/switchroot/ios/bl33.bin` and `./out/v2-linux/switchroot/ios/bootargs.txt` to
   `switchroot/ios/` on the FAT32 partition, then boot the `iOS` entry in Hekate.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

## Contributing

Pull requests are the only contributions accepted. Fill in every section of the PR template, because I likely won't look
at your PR otherwise. [Contributing](https://ios-on-switch-lmao.brunostjohn.com/contributing) covers building and
testing.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

## License

The project's own code is licensed under GPL-2.0-only (see [LICENSE](LICENSE)). Upstream code keeps its own licence, as
[NOTICE](NOTICE) explains.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

## Acknowledgments

Thanks to these projects and the people behind them:

- Bruno St John's [ios-on-switch-lmao](https://github.com/brunostjohn/ios-on-switch-lmao)
- [UniXNU](https://github.com/UniXNU/UniXNU) and [UniXNU-qemu](https://github.com/xVanTuring/UniXNU-qemu)
- [hekate](https://github.com/CTCaer/hekate) by CTCaer
- [switchroot](https://gitlab.com/switchroot), including
  [nx-firmware](https://gitlab.com/switchroot/android/nx-firmware) and the
  [L4T kernel](https://github.com/CTCaer/switch-l4t-kernel-4.9)
- [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel)
- [IOS-26-Hot](https://github.com/nithinyadavamaraboina-online/IOS-26-Hot)
- [nullmoth](https://github.com/nullmoth/nvidia-macos-driver)
- [metal2vulkan](https://github.com/steelbrain/metal2vulkan) by steelbrain
- [Mesa](https://mesa3d.org) and its [NVK](https://docs.mesa3d.org/drivers/nvk.html) driver, and
  [nouveau](https://nouveau.freedesktop.org)
- [Linux](https://www.kernel.org) and NVIDIA's [L4T](https://developer.nvidia.com/embedded/jetson-linux)
- [libvpx](https://chromium.googlesource.com/webm/libvpx)
- [Berkeley SoftFloat](https://github.com/ucb-bar/berkeley-softfloat-3)
- André Eikmeyer's
  [brcmfmac AWDL series](https://lore.kernel.org/linux-wireless/?q=brcmfmac+AWDL)<!-- TODO(url): the series' cover letter on lore.kernel.org -->
  (LKML, 2026-11-04) and [KaiT2en](https://github.com/kaiT2en)'s t2-drop<!-- TODO(url): t2-drop's repository -->
- [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)
- [Bergamota](https://github.com/ry-diffusion/Bergamota)
- [ios-sweet](https://github.com/dipa-studio/ios-sweet)
- [switch-frame-tap](https://github.com/TomasUribe/switch-frame-tap) by TomasUribe
- [libdrm](https://gitlab.freedesktop.org/mesa/libdrm), [libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo),
  [FFmpeg](https://ffmpeg.org) and [LZ4](https://github.com/lz4/lz4)
- Infineon's [Wi-Fi Host Driver](https://github.com/Infineon/wifi-host-driver)
- Apple, for publishing [XNU's source](https://github.com/apple-oss-distributions/xnu)

<p align="right">(<a href="#readme-top">back to top</a>)</p>

---

Apple, iOS, iPadOS and the Apple logo are trademarks of Apple Inc. Nintendo Switch is a trademark of Nintendo. This
project claims no ownership of them and intends no infringement.
