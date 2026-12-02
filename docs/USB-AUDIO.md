# Uke USB 音频

| 层级 | 已确认结果 |
| --- | --- |
| 外设 | TLCT `YUNJI43198PRO`，`2fc6:f0fc`，480 Mbps，配置 1 |
| 首个缺口 | 默认预链接遗漏 `AppleUSBAudio`；`c826eef` 已固化同版原厂 901.48，新增闭包仅该 kext |
| 驱动复测 | 候选 `5ab9e34406e6` 已部署；启动 `4D89EDA9155E4757BBB9CFCC9D9A90AC` 的 usbaudiod 创建设备，CoreAudio 激活 AudioObjectID 74 并发布输出端口 83 |
| 用户结果 | 用户仍看不到可用音频设备；该端口 SupportsRoutability=YES、IsRoutable=NO |
| 第二个缺口 | `/product/audio` 缺失，acousticID=0，查找不存在的 J820 tuning 目录，VirtualAudioGraph 配置加载失败，路由报告 RoutingNotSupported |
| 原厂选择 | 24A446 J820 ADT 使用 acoustic-id 2029、wireless-splitter 1；同版 OS 提供 AID2029 路由配置 |
| 声学身份复测 | `84b3e8a056b2` 已部署；启动 `496C4DCDA0034EC89BE9EED3DFB264A4` 确认 AID2029 加载通过，输出仍 quies=1／rout=0 |
| 当前候选 | `18a27200039d`：VirtualAudio 虚拟设备的有线端口休眠策略转向原有关闭分支；默认 payload 和完整回读通过 |
| 实机门禁 | 待当次授权部署，核对端口 quies=0／IsRoutable=YES、输出选择、左右声道、音量与重插 |

本次重启的设备时钟回到 2026-11-15，日志 UTC 标记为 2026-11-14 22:05～22:07；启动 UUID 区分本轮与此前日志。AID2029 软件身份已在实机生效，路由故障继续沿有线端口策略定位。

默认入口为 core 的 `./unixnu build kernel`、`./unixnu build payload`，封包工具为 `scripts/pack-uke-vendor-boot.py`。仅 ADT 变化时复用已经通过校验的内核，通过 payload 正式重建生成新设备树。

| 工作区证据 | 内容 |
| --- | --- |
| `uke-artifacts/evidence/2026-11-30-usb-audio/` | 缺驱动时的两次枚举与原厂驱动元数据 |
| `uke-artifacts/evidence/2026-11-30-usb-audio-retest/` | 同次启动设备／端口已发布、配置缺失和不可路由日志，原厂 J820 ADT 与 AID2029 配置对照 |
| `uke-artifacts/releases/2026-11-30-uke-usb-audio-routing/` | 当前候选与完整镜像回读结果 |

板载 ADSP、FS19xx 与 WCD939x 端点另见 [DSP 与板载音频](DSP-AUDIO-POWER.md)。

## 有线端口策略

MediaExperience 日志报告 `QuiesceableWiredConnection` disabled，但 VirtualAudio 在 `IsVirtualDevice=1` 且 input_picker 开启时，提前返回启用有线端口休眠。小尾巴输出端口以 quies=1、rout=0 发布。

| 检查 | 结果 |
| --- | --- |
| 原厂插件 | 24A446 VirtualAudio，UUID `6776A3C82BFF39188FAA0A284018EB88` |
| 策略 | `+0x121360`；虚拟设备条件跳转位于 `+0x1213a8` |
| 修改 | 该虚拟设备分支改走原有 `+0x1213f8` 关闭分支；非虚拟路径及流／音量／USB 协议代码保持 |
| 守护 | `board.toml` 内 text_fixup 覆盖 16 字节原文，实际只改变一条跳转 |
| 回放 | `scripts/check-usb-audio-policy.py` 执行真实策略，32 组环境／128 次原版、修正版与缓存调用通过；非虚拟分支逐组一致 |
| 原始证据 | `uke-artifacts/evidence/2026-11-30-usb-audio-routing-retest/` |
| 验收 | 有线策略候选 `18a27200039d` 待部署，实际路由与播放待验收 |

这项策略不一致是当前单变量验证对象；宿主回放验证条件和缓存行为，实际路由结果由实机记录。
