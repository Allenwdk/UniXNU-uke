# Uke 原生 Metal A732

Uke 的首个原生 Metal 测试镜像目标为 iPadOS 27.0.1（24A446）。设备芯片 ID 为 `0x43030b00`，原厂设备资料称 Adreno 732，Mesa 设备表使用 `FD735`。驱动的本地分支为 `Allenwdk/NativeMetal:feat/a735-bringup`。

| 层 | 候选配置 |
| --- | --- |
| GPU | 3 个 CCU，1.5 MiB GMEM，GMEM 颜色 CCU 起点 `0x17a000`，Sysmem 颜色 CCU 起点 `0xc0000`，tile 对齐 96×32 |
| 编译 | AIR → NIR → IR3，静态 Mesa `85fda3b36405`，以芯片 ID 隔离着色器缓存 |
| 提交 | `arm64e-apple-ios27.0` 走 IOKit NativeAdreno ABI v2，使用现有 Method 19 提交清单登记 IOSurface 访问 |
| 发现 | 测试构建用 `sheng-gpu-metal=2`，由 `IOAcceleratorES` 发布 `NativeAdrenoMetalV2.bundle`。值 `1` 对应现行 AdrenoMetal |
| 显示 | Uke 的生产者围栏与 DPU 锁存流程由现有内核和显示驱动处理 |

## 构建与回退

从核心工作树 `UniXNU/` 使用 `scripts/build-native-metal-ios27.py` 构建。Linux 环境沿用 Uke 的 `.cache/ios-toolchain/bin` xcrun 工具链和 Rust 1.98.0 rust-src。将已安装的 iPhoneOS 27.0 SDK 传给 `--header-sdk`，将现有 ld64 可读取的 iPhoneOS 18.5 SDK 传给 `--link-sdk`。脚本从 Mesa Git 对象提取指定 tree，Meson 只构建链接所需的静态编译器归档。

`scripts/package-uke-native-metal.py` 从已验收的 Uke runtime 生成候选 addon 和 owner trust。本机 `unixnu.local.toml` 将两份文件与 `sheng-gpu-metal=2` 固定为默认输入。使用 `./unixnu build kernel` 和 `./unixnu build payload` 构建，再用 `scripts/pack-uke-vendor-boot.py` 和 `scripts/check-uke-native-metal-image.py` 封包和回读。

| 配对 | 镜像入口 |
| --- | --- |
| NativeMetal 测试候选，`vendor_boot` SHA-256 前缀 `e29bedec6933` | [配对镜像与校验](../../uke-artifacts/releases/2026-12-01-uke-native-metal-a732/README.md) |
| 已实机验收的 AdrenoMetal，`vendor_boot` 前缀 `d453fd276e7c` | [回退配对](../../uke-artifacts/releases/2026-12-01-uke-render-worker-policy/README.md) |

## 验证状态

- 宿主 schema、83 项 Rust 测试、C++ ASan/UBSan 和 Rust/C++ 端到端检查通过。A732 的 PM4 dump 解码得到 `0x43030b00`、TP UBWC flag hint 和两组预期 CCU 偏移。
- iOS 27 Bundle 链接、PAC 改写、4 KiB 签名和镜像回读通过。封包中的插件 CDHash 为 `32d5932b87b6c9c6d8cc8d36c82979b19e60a036`。
- 宿主 AIR 样本编译通过 QuartzCore 203/249、ImageIO 11/27。QuartzCore 剩余条目涉及名为 `block` 的参数元数据及探针未提供的第 67 号函数常量。ImageIO 剩余条目涉及参数元数据和 argument buffer。A740 对照重现 QuartzCore 编译覆盖和 Core Image AIR Mach-O 拒绝，后者待适配。
- 首次实机已进入桌面。用户报告严重卡顿，图标和壁纸加载失败。实机 `IOAcceleratorES` 属性选中 `NativeAdrenoMetalV2`，启动 `EBDA0DDE588045DF90662E6B4E7221B5` 的统一日志与首版插件 UUID 匹配。[实机结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-a732/hardware-results.json)

| 路径 | 首版实机证据与后续候选 |
| --- | --- |
| 图标 | `df3c8a4f5a9a` 的启动 `578A9836` 中，`iconservicesagent` 有 46 次渲染 pass 设置或回放拒绝、2 次 GMEM tile 规划拒绝。新候选允许有显存背书的 MSAA 清除 pass 使用已有 GMEM 清除预遍历后切入 Sysmem，并细化其余拒绝阶段。图标复测待验。 |
| 壁纸 | `df3c8a4f5a9a` 实机已显示壁纸，用户报告渲染仍有异常。Mercury 首版 Celosia 的 `air.fast_sincos.f32` 已修复，复测日志另有 6 次 compute 寄存器检查拒绝。新候选记录常量长度、全精度和半精度寄存器数、分支栈数值。 |
| ImageIO | `xdr::convert_image_to_image_reduce` 在 `imgIn+8` 的第二平面读错字段。候选修正 AIR 嵌套布局前缀和起始字段 ID。样本随后到达现有的 32 槽资源上限，观测到字段 ID 37。 |
| 显示与卡顿 | 用户报告仍严重卡顿，并看到画面从上往下更新。启动配置选择 120 Hz 直扫，原生插件此前缺少现行 Uke BackBoard 的 BGRA 选择路径。新候选接入带 24A446 指令守卫的选择，并记录前 8 个符合内屏几何的 IOSurface 格式。等待实机锁存和画面复测。 |

[桌面复测的同启动结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-desktop-recheck/hardware-results.json)

## PR #19 本地合并

内屏候选 `94b2ab19744d` 的启动 `A6A47629` 确认 3200×2136 BGRA 与 12,800 字节行跨度。用户确认桌面滑动恢复流畅，图标、壁纸渲染和应用打开动画仍需处理。日志中的图标拒绝集中在 Sysmem framebuffer fetch，应用打开时 SpringBoard 与 BackBoard 的部分 compute 批次被异常分支栈值拒绝。[内屏复测结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-panel-recheck/hardware-results.json)

候选 `71a4de7669b8` 包含上游 `516d1c0`，本地合并为 `b99dc6a`。保留上游 Gen7 编译器排程与 macOS 预算，iPadOS 复用 Uke IOKit 提交和原有预算。另补单层 UBWC Sysmem framebuffer fetch 的补齐层跨度，136×136 宿主用例由 `-12` 变为 `0`。整包回读通过，图标、打开动画与壁纸待实机复测。[上游 PR](https://github.com/UniXNU/NativeMetal/pull/19) · [合并候选](../../uke-artifacts/releases/2026-12-01-uke-native-metal-pr19/README.md)

## 与 sheng 的原生显示路径对齐

| 层 | 24A446 默认实现 |
| --- | --- |
| GopFramebuffer | 3200×2136 BGRA，120 Hz，原生 @2x，270°。逐表面生产者围栏、IRQ 唤醒和定时器兜底驱动三阶段直扫。CTL_FLUSH 确认前保留硬件读取的槽位。GOP 接管使用启动帧缓冲的实际地址和行跨度。 |
| 完成通知 | 原始 Legacy 槽位 253 提供完成时钟。它在原始完成记录中供交换通知使用。对已确认的内屏直扫，返回 DPU 锁存的绝对时间。GOP 内存传输沿用原始时钟。 |
| BackBoard | 在独立 NativeMetal 插件中按名称启用三缓冲，逐屏保存自由唤醒的时间状态。开关为 `ca-triple-buffer=0` 和 `ca-free-wakeup=0`。`ci-mps=1` 显式启用 Core Image 的 MPS，客户端已设置的环境值优先。 |
| AIR 缓存 | BackBoard 以 UID 501 写入 mobile 缓存目录，其他进程通过只读挂载 `/System/Library/Extensions/NativeAdrenoMetal.cache` 读取。AIR 条目沿用校验和、芯片和编译器版本隔离，依次检查文件及目录的所有权、模式与软链接。 |
| 渲染优化 | A732 的 Gen7 编译器、GMEM/IB2、framebuffer fetch、PSO 状态段、PM4 环、只读导入、BO 回收与显式围栏退休复用 `nm01–nm04a` 和 PR #19。用本板现有批次与资源预算。 |

NativeMetal `817c5e6` 和 GopFramebuffer `320412a` 的默认配对 `eea7a79e2597` 已完成宿主和整包回读。双屏诊断配对 `8e260e6254bd` 使用相同内核和插件，启动时开启 DP 桌面、GPU 追踪和显示诊断。两个配对均待实机。 [候选与验收](../../uke-artifacts/releases/2026-12-01-uke-native-metal-parity/README.md)
