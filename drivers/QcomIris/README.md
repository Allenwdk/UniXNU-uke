# Qualcomm Iris on Uke

The SM7675 driver supplies H.264 and HEVC to the iPadOS 27.0.1 (24A446)
VideoToolbox paravirtualization service. The initial mode is selected by the
`uke-video` board argument.

| Value | Boot behavior |
| --- | --- |
| `0` | Use the system codecs; disables the Iris service. |
| `1` | Start and stop the Iris firmware and record the PAS and HFI results. |
| `2` | Uke default. Run the self-test and register H.264 and HEVC hardware decode. |
| `3` | Run the self-test and register decode and 8-bit H.264 and HEVC encode. |

`log-video=1` enables firmware diagnostic messages. The media session log
records direction, codec, size and the number of buffers received by the VPU
and returned successfully. The initial clock is the 192 MHz Cliffs operating
point. The mode-1 image tests this point first.

## Source and inputs

- Sheng `b9223ad4020a669b1e62b11fb46c8fbcbafd9b1d` supplies the C HFI,
  session and buffer implementation and the VideoToolbox transport.
- The Cliffs reference is MiCode `5712080a4b0c0b1a879e6d145c601c649ddaddfd`
  and the Uke Linux video series at `fd33b9174872395fc215bfad5127e525eb423467`.
  The board clock and SMMU code start from Sheng's SoC commits `e2c6d4c` and
  `f04fd8b`. The firmware MMIO addresses follow the Uke device-region records
  in that Linux series.
- VideoToolbox's 24A446 cache confirms the service name, the `eset` keys
  `,key` and `,val`, and the `efrm` frame properties key `,fpr`.
- Extract `/firmware/vpu30_2v.mbn` from the OS4.0.4.0.XOZCNXM ODM image
  into the private path in `board.toml`. The build verifies the pinned bytes
  and SHA-256 before linking the read-only kernel object.

Run the driver tests with `ARM_SMMU_4K_DIR=/path/to/UniXNU/kits/ArmSmmu4K sh
drivers/QcomIris/tools/check.sh`. The Uke register model in
`package/tests/uke_video_platform_host.c` links `Sm7675VideoCc.c` and
`Sm8550AppsSmmu.c`. The hardware application test starts after the firmware
self-test passes on the tablet.
