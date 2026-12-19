# UniXNU uke

Device support for Xiaomi Pad 7 / POCO Pad X1, codename `uke`, with Qualcomm
SM7675 (Cliffs) and Adreno 732 (`0x43030b00`, Mesa FD735). The device profile
selects [UniXNU-sm7675-common](https://github.com/Allenwdk/UniXNU-sm7675-common)
and targets **macOS 27.3 (26C5035r, `arm64e`)** via `uke_macos27_defconfig`.
The kernel uses the upstream 16 KiB CPU page baseline with 4 KiB GPU SMMU
tables. Uke-specific storage, display and firmware inputs remain hardware
adaptations.

## Structure

| Path | Contents |
| --- | --- |
| `porting.toml` | Subsystem inputs, findings, evidence and completion criteria |
| `board.toml` | Device configuration and component selection |
| `feeds.toml` | Pinned SoC, driver and platform source revisions |
| `configs/uke_macos27_defconfig` | macOS 27.3 device kernel settings |
| `dts/uke.dts` | Memory map, CPU selection, display and peripheral configuration |
| `patches/xnu/series` | Board patches |
| `proprietary-files.txt` | Firmware input paths |
| `package/` | Device policy, display, input, keyboard, audio, pencil and diagnostics |
| `scripts/` | NativeMetal packaging, vendor_boot packing and inspection tools |

[Adreno735](https://github.com/Allenwdk/Adreno735) (mounted at `drivers/Adreno740`)
and [NativeMetal](https://github.com/Allenwdk/NativeMetal) (`feat/a735-bringup`,
selected with `sheng-gpu-metal=2`) provide the default native Metal → Adreno 732
GPU path, with [AdrenoMetal](https://github.com/Allenwdk/AdrenoMetal)
(`metal2vulkan` + Turnip) retained as an alternate runtime. Shared SM7675 GMU,
SMMU and platform operations live in
[UniXNU-sm7675-common](https://github.com/Allenwdk/UniXNU-sm7675-common); `uke`
supplies GPU OPP/votes, `gen71100` firmware inputs, reserved memory and panel
integration (270° rotation, 120 Hz scanout).

`ShengUfs` provides UFS storage and Data persistence, [GopFramebuffer](https://github.com/Allenwdk/GopFramebuffer)
handles panel and DisplayPort scanout, `ShengHidInput` and the board touch/pen
bridges handle touch, Focus Pen Pro and keyboard cover input,
[Ath11kWifi](https://github.com/Allenwdk/Ath11kWifi) (mounted at
`drivers/Ath12kWifi`) provides WCN6750 Wi-Fi, and ADSP/SSC bridges provide
audio, battery and motion sensors. The 160 MiB FAT payload is transported in a
UEFI-compressed `vendor_boot.img` (< 96 MiB) paired with
[uefi-uke](https://github.com/Allenwdk/uefi-uke).

## Development record

Maintain [porting.toml](porting.toml) with every subsystem change and run
`python3 scripts/porting-record.py check` before publishing. It records
hardware, configuration, procedures, findings, evidence and completion criteria.
Maintainers and agents follow the [porting records guide](https://unixnu.com/porting/records).

## Build

From a configured [UniXNU](https://github.com/Allenwdk/UniXNU) workspace (with
machine-local private inputs in ignored `UniXNU/unixnu.local.toml` and
`UniXNU-uke/local.toml`):

```sh
./unixnu build kernel
./unixnu build payload
```

For a fresh checkout:

```sh
./unixnu defconfig uke_macos27_defconfig -D ../UniXNU-uke
./unixnu fetch -D ../UniXNU-uke
```

- Private inputs (IPSW, stock 24A446 trust cache, owner Data seed, platform
  `unique_chip_id`, signed `gen71100` / modem / ODM firmware) stay local and are
  never committed to any repository.
- After GPU frontend or kernel changes, rebuild the standalone `NativeMetal`
  bundle (`UniXNU/scripts/build-native-metal-ios27.py`), repack `gpuaddon.bin`
  and `owner-trust.bundle` (`scripts/package-uke-native-metal.py`), and wrap
  `payload.uefi` into `vendor_boot.img` (`scripts/pack-uke-vendor-boot.py`).
- Flash paired `boot.img` and `vendor_boot.img` to both slots (`boot_a`,
  `vendor_boot_a`, `boot_b`, `vendor_boot_b`), set slot A (`fastboot set_active a`),
  and reboot. Do not wipe `userdata`.

## Documentation

- [Building](https://unixnu.com/building)
- [Device repository specification](https://unixnu.com/porting/device-repository)
- [Device-tree specification](https://unixnu.com/porting/device-tree)
- [Component catalog](https://unixnu.com/reference/components)
- [Uke porting progress](docs/PROGRESS.md)
- [Uke iPadOS 27 GPU notes](docs/GPU-IOS27.md)
- [Uke repository conventions](AGENTS.md)
