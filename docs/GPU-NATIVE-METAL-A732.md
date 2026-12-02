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
| AIR 缓存 | BackBoard 写入本进程的缓存，原有 mobile launchd 作业将已校验的 A732 条目发布到持久目录。进程通过只读挂载 `/System/Library/Extensions/NativeAdrenoMetal.cache` 读取。macOS 沿用由 `_windowserver` 写入、`/Library/GPUBundles/NativeAdrenoMetal.cache` 只读分发的路径。 |
| 渲染优化 | A732 的 Gen7 编译器、GMEM/IB2、framebuffer fetch、PSO 状态段、PM4 环、只读导入、BO 回收与显式围栏退休复用 `nm01–nm04a` 和 PR #19。用本板现有批次与资源预算。 |

NativeMetal `817c5e6` 和 GopFramebuffer `320412a` 的默认配对 `eea7a79e2597` 已完成宿主和整包回读。双屏诊断配对 `8e260e6254bd` 使用相同内核和插件，启动时开启 DP 桌面、GPU 追踪和显示诊断。两个配对均待实机。 [候选与验收](../../uke-artifacts/releases/2026-12-01-uke-native-metal-parity/README.md)

默认配对启动 `7D9B5D3A` 实机确认图标正常。开关 App 动画闪烁、卡顿，壁纸仍有马赛克。同启动 BackBoard、SpringBoard、Mercury 壁纸共记录 66 次 compute 分支栈拒绝。后续配对 `32627a8caf48` 将 compute 参数通过固定布局的描述符提交，并通过 84 项 Rust 测试和镜像回读。 [实机记录](../../uke-artifacts/releases/2026-12-01-uke-native-metal-parity/hardware-results.json) · [Compute 对照配对](../../uke-artifacts/releases/2026-12-01-uke-native-metal-compute-binding/README.md)

Compute 对照版启动 `D0DB4755` 仍闪烁。BackBoard 的 48 次和 Mercury 的 6 次拒绝发生在描述符检查之后。原 arm64e 构建脚本误将 Rust 函数内部的 LLVM 跳转表改写为 PAC 跳板，覆盖仍在使用的 `x16`。原生 compute 计划在到达分支目标后读取这个寄存器作为分支栈。修复后保持函数内部跳转，外部间接调用继续经过 PAC 跳板。对链接后二进制的指令回放复现了现场异常值，修复版保留了输入值 0、2 和 64。 [对照实机结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-compute-binding/hardware-results.json) · [指令回放](../../uke-artifacts/releases/2026-12-01-uke-native-metal-pac-jump-table/arm64-repro.json)

跳转表修复版 `eee8d8336baa` 的启动 `47B50DEB` 已由用户确认开关 App 动画不再闪烁。日志采样中旧分支栈拒绝为零，Mercury 渲染器为 `celosia.hero`。用户报告壁纸仍有马赛克。 [实机结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-pac-jump-table/hardware-results.json)

壁纸对照 `48a9b4fa9197` 让原生编译器为直接绑定的 `air.is_null_texture_2d` 生成 GPU 查询。着色器读取按阶段打包在绑定表内的 128 位掩码。真实 Celosia 片元样本的掩码门限由编译回归核对。默认 addon 与配套 trust 已固定，马赛克待实机对照。 [对照候选](../../uke-artifacts/releases/2026-12-01-uke-native-metal-texture-presence/README.md)

用户确认 `48a9b4fa9197` 仍有马赛克，并报告每次开机后首轮操作卡顿。启动 `C4F49CA6` 记录 BackBoard 沙盒拒绝写共享目录，应用临时位置写入 37 个不同 AIR 条目。缓存候选 `689950bb7ed6` 优先使用持久目录、后台原子写入，并附有 215 个预编译 A732 条目。整包回读通过，实际首轮帧时间待验证。 [实机结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-texture-presence/hardware-results.json) · [缓存候选](../../uke-artifacts/releases/2026-12-01-uke-native-metal-air-cache/README.md)

缓存版启动 `4E2ADF3B`，用户估计首轮约 1 FPS、重复后约 45 FPS。BackBoard 前 128 次请求的 108 次冷编译累计 50.43 秒，20 次命中内置缓存。BackBoard 的持久目录由原沙盒拒绝，实际发布在本进程临时目录。 [实机记录](../../uke-artifacts/releases/2026-12-01-uke-native-metal-air-cache/hardware-results.json)

发布候选 `c53f10d1aa8e` 由原有 `mobile` launchd 作业发布 BackBoard 实际编译的条目。读取、发布和整包回归通过。先核对现场发布计数，再重启核对共享命中及首轮耗时。 [发布候选](../../uke-artifacts/releases/2026-12-01-uke-native-metal-air-publisher/README.md)

用户确认 `c53f10d1aa8e` 重启仍严重卡顿。原沙盒拒绝查找服务。启动 `8C73DE8F` 的 BackBoard 前 128 次请求中有 107 次冷编译，累计 50.98 秒，107 个条目写到临时目录，共享命中为零。iPadOS 生产 Mesa 对照 `e9aeaa851920` 的 QuartzCore 宿主冷处理时间下降约 27%，215 个 AIR 种子逐字节一致。 [实机证据](../../uke-artifacts/releases/2026-12-01-uke-native-metal-air-publisher/hardware-results.json) · [编译对照](../../uke-artifacts/releases/2026-12-01-uke-native-metal-production-mesa/README.md)

原有 `org.unixnu.shader-cache.worker` 定期发布 BackBoard 私有缓存条目，并从系统挂载回读。首版 `381c2c62e1c2` 的作业在启动 `DAEA6704` 中被签名策略拒绝 35 次，用户报告卡死。修正版 `38983738a82a` 复用 24A446 已实测的系统服务启动角色。启动 `40A9DE25` 发布并回读 116 个 A732 条目，启动 `DEF84F39` 确认保留。首 64 次请求的共享命中由 0 增至 49，冷编译累计由 21.93 秒降至 1.51 秒。实机首轮交互帧时间和壁纸画面待验。 [首版拒绝证据](../../uke-artifacts/releases/2026-12-01-uke-native-metal-autonomous-air-cache/hardware-results.json) · [跨重启实机对照](../../uke-artifacts/releases/2026-12-01-uke-native-metal-air-service-role/hardware-results.json)

## Celosia 壁纸原生分辨率

系统截屏中的色块沿像素轴每两格重复，局限在壁纸图层。实机启动 `75859A7D` 核对到 Mercury 的原始比例为 2×，实际 IOSurface 为 2136×3200，两处壁纸取样与前版逐像素一致。SpringBoard 获取缓存快照，同时 `Composite.atx` 两次写入失败。撤回比例及备用快照格式试验，默认继续使用已验证共享 AIR 缓存的 `38983738a82a`。可选 `--wallpaper-trace` 记录原始捕获尺寸、持久化缩放、编码输入与返回值，以定位待修的接口。[像素与 ABI 取证](../../uke-artifacts/evidence/2026-12-01-native-metal-celosia-pixels/README.md) · [同启动实机对照](../../uke-artifacts/releases/2026-12-01-uke-native-metal-celosia-native-scale/hardware-results.json)

原路径诊断版在 `8350885F` 启动确认三次同线程失败。持久化缩放为 1.00，ImageIO 收到 2136×3200、8704 字节行跨度的 8 位 BGRA 输入，最终返回错误 2。上游 PR #21 修复旧像素随回收纹理 BO 泄入新纹理，PR #24 修复描述符缓存发布竞态。Uke 同时具备这两处旧实现。当前实机证据定位到 ATX 写入，尚未取得其中的内部错误。[同线程证据及上游对照](../../uke-artifacts/releases/2026-12-01-uke-native-metal-celosia-verified-trace/README.md)

### 壁纸取证流程

1. 保存同一启动的 GPU 插件 UUID、Mercury 捕获几何、ATX 返回值和系统截屏。优先使用截屏原像素，统计横纵边缘的奇偶相位。
2. 在实际失败处复用同一输入和系统编码选项。诊断版 `2c18659d9fc4` 将原始图像与独立数据提供器交给同一 ATX 写入器，并取 ImageIO 的内部错误。如果异常已经出现在编码输入，回到同一渲染目标核对资源绑定和采样。
3. 对 GPU 发射拒绝使用 sheng 的失败批次转储和主机回放。像素复验同时保留纹理与渲染目标；解码成功只覆盖命令流。原始渲染与写入过程保持原参数，诊断使用单独镜像。Uke 的 ABL 需要从 `vendor_boot` 交付 payload，采用 Uke 的授权写入流程。

[本轮诊断](../../uke-artifacts/releases/2026-12-01-uke-native-metal-celosia-atx-replay/README.md) · [LLM-Docs 实测流程](https://github.com/UniXNU/LLM-Docs/pull/8) · [PM4 回放代码](https://github.com/UniXNU/NativeMetal/pull/29)

### 非整组 compute 发射

`dispatchThreads` 以前只向着色器常量传递精确网格，PM4 仍执行向上取整后的全部线程。NativeMetal `0dcf739` 使用 Turnip 的 A7xx 网格寄存器语义，传递尾组实际尺寸，并保留原有整组命令记录。宿主验证 197 线程、64 线程分组与非法尾组的发射行为。图库实机已有多种壁纸的 ATX 快照失败，诊断候选仅记录 BGRA 到 R32Uint 的 compute 函数和网格，以判定该缺陷是否实际触发。实时 MSAA 预览的马赛克另按同壁纸像素对照验收。[现场记录](../../uke-artifacts/evidence/2026-12-01-native-metal-wallpaper-gallery-live/README.md)


### NativeMetal 上游 PR 集成

PR #19–#30 的 head 均已进入本地驱动历史，最终提交为 `3b5d904ffdab`。A732 保持 Uke 的命令和内存预算，保留 4× MSAA TILE6_3、精确 compute 网格和显式围栏退休。PR #30 的 A750 Sysmem 策略按芯片启用。原生 PM4 提交将提交串行锁与设备资源锁分离，提交前复核资源，成功提交后更新缓存所有权。当前默认配对 `7748a98b9845` 通过 schema、87 项 Rust 测试、PM4、签名及整包回读，215 个 AIR 种子暖读全命中，待实机。[上游 PR](https://github.com/UniXNU/NativeMetal/pulls) · [镜像与回读](../../uke-artifacts/releases/2026-12-01-uke-native-metal-upstream-pr20-30/README.md)

精确 compute 网格探针版启动 `133B164C` 中，Celosia 黑卡、闪黑和马赛克仍可复现。现场 74 次 BGRA 到 R32Uint 的 compute 是 VideoToolbox 尺度及色彩转换，全部使用完整工作组。该版本的运行证据继续用于核对实际绘制与 ATX 写入分支。[同启动实机结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-exact-compute-grid-trace/hardware-results.json)

实机壁纸日志的 `load=2` 按 Metal ABI 对应 `Clear`。A732 宿主重建 2136×3200 的 BGRA8 pass，80 个 tile 均执行 4× GMEM 清除，再以 CCU 平均 resolve 写入 1× 目标。改用 TILE6_3 的实机像素相位读数与线性版一致。逐样本 GPU 像素仍待对照。[MSAA 复核](../../uke-artifacts/evidence/2026-12-01-native-metal-celosia-msaa-check/README.md)

同帧诊断 `03b452203879` 在实机启动 `868B5A77` 记录 163 条全分辨率 4× 渲染遍。44 个原始失败请求同时记录 `kCGImagePropertyASTCEncoder`。同帧探针未触发，正式默认镜像仍为 `7748a98b9845`。[日志结果](../../uke-artifacts/releases/2026-12-01-uke-native-metal-wallpaper-one-round/hardware-results.json)

探针修正版 `932390ff6f73` 的启动 `602CA3FE` 取得 11 帧同帧成对结果。4× 附件已有 2×2 边缘，1× resolve 对 2,255,616 个采样点与四样本平均在 1 个通道值内。Celosia 的原生片元着色器共六次实际绘制，ATX 错误仍独立跟踪。[同帧实机证据](../../uke-artifacts/releases/2026-12-01-uke-native-metal-wallpaper-rearm/README.md)

NativeMetal `855d64b` 对齐 Metal 的精细片元导数。原始 Celosia AIR 两种 iPad 变体从 `DSX/DSY` 改发 `DSXPP/DSYPP`。87 项 Rust、iPadOS 构建和 4 KiB 签名整包回读通过。默认 `176bfd8e3ff1`，同帧复测 `a98505fdc0b2`，实机待验。[镜像与指令证据](../../uke-artifacts/releases/2026-12-02-uke-native-metal-fine-derivatives/README.md)

精细导数诊断启动 `DE51B9F6` 的 10 帧像素相位明显改善，用户仍看到颗粒。`d639463` 复用 m2v 的 ASTC 4×4／8×8 块顺序与 watermark，补齐原始写入和预排列读回接口。诊断 `89a6c0926736` 启动 `E8CF3AF6` 中，Mercury 27 次原始 ATX 保存成功，图库卡片可以加载。Celosia 实时动画仍有颗粒，静态预览清晰。六帧的 4× 颜色样本已有异常，1× resolve 仍与四样本平均对齐。[代码与镜像](../../uke-artifacts/releases/2026-12-02-uke-native-metal-atx-layout/README.md) · [实机截屏及像素对照](../../uke-artifacts/releases/2026-12-02-uke-native-metal-atx-layout-trace/README.md)

诊断 `80432ae46e0f` 启动 `3A1F8790` 中，两个 Mercury 进程的真实绘制绑定了 512×512 R8 噪声、10 级 mip 和线性 repeat 采样器。`6a829ac2f228` 启动 `EF2D7368` 的两帧中，第 0 级像素摘要与系统原始纹理一致，其余九级逐级双线性平均的最大误差为 1。用户仍能复现马赛克，接下来按实际片元采样及导数的执行核对。[描述符及常量实测](../../uke-artifacts/releases/2026-12-02-uke-native-metal-celosia-noise-inputs/hardware-results.json) · [同帧像素与宿主编译对照](../../uke-artifacts/releases/2026-12-02-uke-native-metal-celosia-mip-readback/README.md)
