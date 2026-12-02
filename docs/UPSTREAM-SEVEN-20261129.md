# Uke 七仓上游整合

状态：源码合并、运行时重建、正式镜像构建与回读通过；实机待验收。

| 上游仓库 | 截止提交 | 本地整合提交 |
| --- | --- | --- |
| UniXNU/AdrenoMetal | `a4f768f65f08cd7c1b1e33588a1d600774641049` | `021c4b458ee2641a289bf107b9513af8b2d924f3` |
| UniXNU/Adreno740 | `18384cb4f5ed73538c05c16ee5e66b8015f39028` | `c1ec6cc80bb2dbee8894f28effbff2c2fc3c0dc2` |
| UniXNU/GopFramebuffer | `96c183498769aadd9af774ee71588570afb9b5e3` | `f81e833b30afd17bf0d1d2232a9204b8fcc8b2f3` |
| UniXNU/DarwinBoot | `98f528dd3c367c22de8635254494b52a0d67e343` | `809a918e9728b6c7ca6d818da1aa7c22814537f0` |
| UniXNU/UniXNU | `47657585ad2b357de7d544e7bd94057d0cef6c13` | `父仓合并` |
| UniXNU/UniXNU-sheng | `279a5668eb4268dfbdc4f9ec607c4edb84263460` | `板级移植` |
| UniXNU/uefi-sheng | `4e782bdcb040f3e5b1754b7f11f28a75e1a98871` | `板级移植` |

## 功能与适配

| 领域 | Uke 实现 | 验证 |
| --- | --- | --- |
| Metal frontend | 动态 feedback、状态去重、pass fusion、in-pass barrier、命令缓冲 IOSurface 生命周期、Dawn/ANGLE 接口和失败回调 | iOS27 编译、私锁/失败回调/blit 回归 |
| Runtime | 0001–0014 顺序重放，保留 0087–0089；紧凑 descriptor 与 4 MiB 内存池；缓存语义版本 2303 | 231 passed / 2 ignored；ios27 和 macos27 类型检查 |
| GPU ABI | Method 19 16/24 B、SurfaceGenTable 子区间保护、共享状态页、围栏通知、抢占老化与恢复 | 5 组 ASan/UBSan 核心回归 |
| Turnip | 提交清单、动态 render-pass reset、精确高度、seed skip、状态页、BO 回收与 Darwin 内存查询；保留 Uke 面板优化 | 全序列逆向重构一致，ios27 重建与签名 |
| Display | 三级直扫、ScanReturn、SnapshotPin、两阶段 PLL、IRQ 唤醒；保留 Uke 分屏 DMA、旋转、DP 和精确生产者围栏 | 5 组 C++20 状态机/快照测试和正式编译 |
| Loader | 窗口外 verified payload 页回收、右下角交接方块；保留 SSC sidecar 与高窗口校验 | 6 组加载器测试与 UEFI 正式构建 |
| UEFI | live FDT 动态区间裁剪；预留 160 MiB 解压目标、压缩源和 FDT，安全回收 handoff 空隙 | 模拟 12 GiB FDT 101/128 描述符、60252 KiB 回收；坏输入回退测试 |
| Board | AGXAccelerator 绑定 GPU provider、queuedAfter、完整 phase1/OBS/PLL 导出、实体按键和键盘/触摸板 CPU 短时提频、右下角启动方块、参数回退；macOS FrameInfo 按 OS 分支保留 | 24A446 PAC/ABI 编译；默认额外诊断关闭 |
| Platform-only | macOS FrameInfo、bundle rootless/图标清理与系统身份保留在 macOS 实现和 profile；Uke 使用 iPadOS 身份与 24A446 布局 | macos27 Rust 检查与 9 项签名修补主机测试 |
| Existing Uke fixes | Phigros 私锁、字体 blit，微信 metallib 可选头与两条跳板，YCbCr 视频进口路径 | 2028 次跳板仿真、字体/锁回归、44 条 ADT 修补回读 |
| Packaging | source pins、gitlinks、默认 addon/trust 和可回退 boot/vendor_boot 配对 | kernel/payload/firmware/bootimg 与完整压缩/FAT/签名回读 |

## 构建身份

- boot SHA-256：`0715d71c0ad1e13ab5826317d6289951cf6e3d51d8155f40e3c2fce99004dcd1`。
- vendor_boot SHA-256：`ae6862a6ebf209504e716ac3daf82f569f502dc238bb011595683edc0b1d327f`，69,271,552 字节。
- Kernel SHA-256：`5702cbad0496951ab7838024c41af2c84f857b1c0f83bbc3557859b89f135224`。
- Runtime ID：`dc095163a384f3074044d9221ac32f29`；插件 CDHash：`aea58d2f12527499476016ef3c8df9d1ef2649a4`。
- 启动命令行 999 字节；`diag=0`、`gpu-trace=0`；44 条 ADT 文本修补保留。
- prelink 保留相同 Apple 组件、2 个历史未解析引用和原占位函数集合。GPU 板级对象使用既有 `__UNIXNU_EXEC` 与 `__UNIXNU_RW` 映射；内核维持 `-O2`。

## 重建与回退

```sh
cd ../UniXNU
./unixnu build kernel
./unixnu build payload
./unixnu build firmware
./unixnu bootimg --ramdisk none
python3 scripts/porting-record.py check --device ../UniXNU-uke
python3 ../UniXNU-uke/scripts/verify-uke-upstream-image.py
```

工作区 release `2026-11-29-uke-seven-upstream` 保存配对镜像、完整 SHA 清单、逐提交与功能映射、构建日志和 `verify.py`。
默认本地构建配置指向该 release 的 addon 与 owner trust。此前微信验收版 `2026-11-29-uke-wechat-impeller` 作为回退件保留。
本轮只生成镜像。设备刷写须另取当次授权。

运行时测试的 consumer-contract 补丁只更新测试、README 和参考 profile：对齐上游紧凑 descriptor 数量，并逐个允许本轮明确保留的优化/诊断开关；生产 Rust 源码与镜像使用的 17 份补丁相同。
macOS 签名修补测试在独立夹具中组合 macOS profile 的两份修补执行；Uke 的微信跳板以 2028 次原有仿真与 ADT 回读验收。

HID 提频沿用上游 `cpufreq-hid-boost=1` 默认；`=0` 保留原触摸提频。周期 idle tick 不延长提频窗口。`scripts/check-cpufreq-hid-host.py` 执行实际采样代码验证按键、触摸、键盘与关闭开关。
