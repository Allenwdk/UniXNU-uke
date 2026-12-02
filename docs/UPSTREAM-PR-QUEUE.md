# Uke 上游 PR 合并表

核对日期：2026-12-01（Asia/Shanghai）。当前 Allenwdk 向 UniXNU 提交的开放 PR 共 **16 个：3 个正式 PR、13 个 Draft**；另跟踪相关作者的 AdrenoMetal #76。先推进独立正确性修复，再按依赖推进原神四组，性能实验保留单独验收。

GitHub 状态、head SHA 和检查结果见[查询快照](releases/2026-12-01-upstream-pr-snapshot.json)。本次 17 个 PR 的检查列表与 reviewDecision 均为空；表中“无冲突”表示 GitHub 返回 MERGEABLE。优先级为本项目建议：P0 故障修复，P1 功能补齐，P2 优化与实验。

## 已有 PR

| 优先级 | 内容 | 上游 PR | 当前状态 | 合并前下一步 |
| --- | --- | --- | --- | --- |
| P0 | Phigros 命令缓冲回调与表面退役死锁 | [AdrenoMetal #79](https://github.com/UniXNU/AdrenoMetal/pull/79) | 正式，无冲突；Uke 打歌实机通过 | 补跑正文要求的 macOS Metal/Vulkan 调度测试；独立优先审查 |
| P0 | 设备目录缺少 evidence 时同步崩溃 | [UniXNU #320](https://github.com/UniXNU/UniXNU/pull/320) | 正式，无冲突；本地目录生成通过 | 审查 4 处兼容读取并合并，恢复目录同步 |
| P1 | pipeline cache 发布／合并与参数缓冲布局查询接口 | [metal2vulkan #1](https://github.com/UniXNU/metal2vulkan/pull/1) | 正式，无冲突；NVIDIA／RADV 宿主验证通过 | 先合运行时接口，记录正式提交，再更新 core translator pin |
| P1 | iPadOS Shader Cache、stderr 沙箱修正、HDR argument encoder | [AdrenoMetal #73](https://github.com/UniXNU/AdrenoMetal/pull/73) | Draft，无冲突 | 依赖 m2v #1 和 core pin；补设备缓存续跑／BackBoard 合并及 HDR 验收，再转正式 |
| P0 | 渲染服务 IOSurface 使用计数改按在途命令持有 | [AdrenoMetal #76](https://github.com/UniXNU/AdrenoMetal/pull/76) | 其他作者正式 PR，**有冲突** | 对照 main、#79 与 Uke 视频修复整理重叠范围，解决冲突并复测表面归还；与 #79 联审 |
| P0 | 原神第 1 组：队列预留清理、压缩资产用途、分离附件与读取快照 | [Metal #80](https://github.com/UniXNU/AdrenoMetal/pull/80) · [core #335](https://github.com/UniXNU/UniXNU/pull/335) · [Docs #3](https://github.com/UniXNU/LLM-Docs/pull/3) | 三个 Draft；Metal／core 无冲突，**Docs 有冲突** | 解决 Docs 冲突，补 Apple 目标验证；依次合 Metal、更新 core gitlink、合 core／Docs |
| P2 | 原神第 2 组：复制裁剪、连续 pass 保留、可选 feedback | [Metal #81](https://github.com/UniXNU/AdrenoMetal/pull/81) · [core #336](https://github.com/UniXNU/UniXNU/pull/336) · [Docs #4](https://github.com/UniXNU/LLM-Docs/pull/4) | 三个 Draft；**Docs 有冲突** | 第 1 组合并后重定位，核对增量和 gitlink，补实际帧时间与目标构建 |
| P2 | 原神第 3 组：可选共用深度／模板存储 | [Metal #82](https://github.com/UniXNU/AdrenoMetal/pull/82) · [core #337](https://github.com/UniXNU/UniXNU/pull/337) · [Docs #5](https://github.com/UniXNU/LLM-Docs/pull/5) | 三个 Draft；**Docs 有冲突** | 第 2 组后重定位；维持 opt-in，补命中率、帧时间及资源生命周期验证 |
| P2 | 原神第 4 组：原生分离深度／模板私有接口 | [Metal #83](https://github.com/UniXNU/AdrenoMetal/pull/83) · [core #338](https://github.com/UniXNU/UniXNU/pull/338) · [Docs #6](https://github.com/UniXNU/LLM-Docs/pull/6) | 三个实验 Draft；**Docs 有冲突** | 第 3 组后重定位；补 GPU 逐位自检、实际调用／回退率、组合构建和 LRZ／GMEM／BO 门禁 |

原神四组干净上游回归依次为 31／32／34／35 项；第 1 组另有 16 轮 C 接口及 128 轮 runtime 预留清理验证。第 4 组现有 35 项结果覆盖 fallback。各组的分支、提交和完整证据见[原神上游审查记录](GPU-UPSTREAM-REVIEW.md)及[审查包](../../uke-artifacts/reviews/2026-11-30-gpu-upstream/README.md)。

## 合并顺序

| 路线 | 顺序 | 配套处理 |
| --- | --- | --- |
| 独立修复 | #79 与 #320 分别推进 | #76 与 #79、视频后续修复联审，明确重复及新增部分 |
| 缓存与 HDR | m2v #1 → core translator pin 接线 → Metal #73 | 接口、前端、runtime 补丁与默认构建须成套可构建；core 接线 PR 待整理 |
| 原神系列 | 第 1 组 → 第 2 组 → 第 3 组 → 第 4 组 | 每组先 Metal，再对齐 core gitlink；Docs 与该组同步落地 |

原神后组目前以 main 为目标，diff 包含前组内容。每组合并后，按旧阶段边界重定位后组；遇 squash 合并时核对实际提交与 gitlink。第 4 组的上游草稿保持实验范围，Uke 本地已启用的 Turnip 路径另行完成资格验证。

## 待整理为 PR 的改动

以下为拟拆分单元；“目标”列是归属建议。正式编号建立后回填已有 PR 表。

| 优先级 | 拟提交内容 | 目标与本地入口 | 已有验证 | 提交前待办 |
| --- | --- | --- | --- | --- |
| P0 | 视频导入弱缓存、在途源租约和表面归还 | AdrenoMetal；`1c41e44`、`61ec746`、`975462f` | 播放初步正常，一分钟内存稳定；32 项 bridge 回归。[视频状态](../../docs/status/video.md) | 与 #76／#79 去重，单列客户端缓存及异步 YCbCr 租约增量；补长时间、退出重进与失败清理 |
| P0 | Phigros 字形上传 blit options 接口 | AdrenoMetal；`cb9a46d`，清理版 `90fd2c7` | 用户确认文字全部正常，复制往返 `wrong=0`。[字体记录](../../UniXNU/docs/zh/drivers/adreno-metal-phigros-fonts.md) | 从含诊断的历史提交提取生产接口与回归，独立审查 |
| P0 | 微信旧 MTLB 可选扩展头解析 | AdrenoMetal／runtime 构建补丁；`a2ec493`、core `e716deca` | 用户确认加载正常，三次退出重开通过。[应用状态](../../docs/status/apps.md) | 对齐解析器实际归属与 runtime 补丁，补旧／新头格式用例，成套提交 |
| P0 | Wi-Fi 自动连接 RSSI 范围 | Uke `package/WifiNet.cpp`；`bf56c18` | `9c5b8a4edc4c` 用户验收通过。[无线状态](../../docs/status/wireless.md) | 提取通用 Apple80211 ABI 修复，核对 sheng 对应实现后确定共享落点；扫描时间戳是复用 sheng `a8809a7`，随 Uke 接线维护 |
| P0 | USB 等时过滤器与后半段完成顺序 | QcomDwc3；feed `b4cafd4` | 原厂回放与旧路径负对照、正式构建及回读通过。[候选](../../uke-artifacts/releases/2026-11-30-uke-usb-iso-completion/README.md) | 先验收 USB 音频持续播放、暂停恢复、重插与角色切换，再提交通用完成链修复 |
| P1 | 合成服务 runtime worker 与 fence watcher QoS | AdrenoMetal `c46b99f`＋core `b5f00bb6` | 启动顺序、35 项 bridge 回归、正式构建及回读通过。[调度证据](../../uke-artifacts/evidence/2026-11-30-app-animation-fix/README.md) | 补无在线 syslog 干扰的切换动画与调度采样；前端和 runtime 两端配套 |
| P1 | iPadOS pacing、系统只读 Shader Cache 与 GPU 私有池接线 | Metal `378468e`＋core `ae0cf5af`＋Uke XNU 补丁 | ABI、缓存与池回归、签名回读通过。[实现](GPU-IPADOS-PARITY.md) | 与 #73 区分范围，逐项拆分；补实机、池分配失败及回退验收 |
| P1 | 精确生产者围栏与内外屏扫描 | Adreno740 `c1ec6cc`、GopFramebuffer `f81e833`＋板级 hook | 内屏原生尺寸／旋转与外屏扩展已验，长尾和双屏帧率仍待优化。[显示](../../docs/status/display.md) · [GPU](../../docs/status/gpu.md) | 对照各仓最新 main 提取 Uke 新增的通用差异，保留板级寄存器与引脚归属 |
| P1 | 内存交接保护与可回收载荷页 | Mu-Silicium `215061d`、DarwinBoot `809a918`、XnuPrelink `64fa5a6` | 七仓正式镜像及完整回读通过。[启动状态](../../docs/status/boot.md) | 核对已合上游部分，提取本地新增；补对应启动件实机验收与内存区间回归 |
| P1 | 休眠唤醒 hook、Data 写回与持久根卷 | ArmCpu `6c66a04`；RamBlock `f95a03b` 所在整合分支 | 早期定时／电源键唤醒和文件外盘实测通过。[电源](../../docs/status/power.md) · [存储](../../docs/status/storage.md) | 按组件拆 PR；核对 main 去重，补合包休眠、唤醒及写回回归 |
| P1 | 新组件登记与共享 SoC 服务 | NativeFocusPenPro、QcomIris、SM7675 SCM／RPMh／QRTR | 笔识别／悬停与视频八项硬件用例通过。[笔](../../docs/status/pen.md) · [视频](../../docs/status/video.md) · [SoC 源码](../../UniXNU-sm7675-common/) | 分成组件源码、catalog／构建接线与设备接线；先明确新组件上游托管位置，固件只保留提取规则与哈希 |
| P1 | 构建预检、失败后拒绝打包、SDK／固件／FAT 输入检查 | core `96cffc18`、`1c59cf37`、`8c4c6132`、`2c1d8709`、`0c843a9c` 等 | 已有生产构建路径与历史检查。[构建规则](../../docs/reference/build.md) | 对最新 main 核对剩余差异，按可独立复现的构建故障拆分，移除仅更新本地 pin 的提交 |

## 保留在设备专题继续验收

| 专题 | 当前处理 | 进入上游队列的条件 |
| --- | --- | --- |
| 键盘闲置失灵与背光 | GPIO98 极性已验收；GPIO116 已恢复边沿读取，`88c498e62baf` 待部署。[键盘状态](../../docs/status/keyboard-cover.md) | 同轮完成静置输入、自动熄灯、拆装与睡眠恢复；移除本次临时诊断，再提取通用修复 |
| SSC／FastRPC／运动 HID | 自动旋转已验，普通 App 双传感器并行待验；相关源码当前含未提交工作。[运动](../../docs/status/motion.md) | 完成源码边界整理、重试与生命周期回归；板级资源留 Uke／SM7675 仓 |
| 板载音频与电池刷新 | PCM／HAL 和电池界面刷新候选待验。[音频](../../docs/status/audio.md) · [电源](../../docs/status/power.md) | 直接 PCM 播放采集、电量变化及断链恢复有同次实机证据 |
| 微信 GLES、墙纸、小组件与 AppSync 策略 | 分别维护故障和版本适配状态。[应用](../../docs/status/apps.md) · [墙纸](../../docs/status/wallpaper.md) · [组件](../../docs/status/widgets.md) | 完成对应场景验收，按通用兼容修复与 Uke 24A446 策略划定归属 |

## 单项 PR 填写表

| 字段 | 填写内容 |
| --- | --- |
| 标题与目标仓库 | 一个明确故障或行为；目标仓库、base 分支与 SHA |
| 触发与修复 | 复现步骤；修复前后行为；生产代码范围 |
| 提交边界 | 本 PR 的提交／文件；关联组件、前置 PR 和配套文档链接 |
| 宿主与目标验证 | 测试命令、结果、目标构建及签名／镜像回读 |
| 实机证据 | 设备、系统、镜像哈希、启动 UUID、用户反馈与记录链接 |
| 默认构建 | feed／gitlink、translator 与补丁版本；无额外参数构建入口 |
| 剩余门禁与回退 | 待验收场景、明确开关和已归档回退镜像 |
| 合并收尾 | 正式 SHA、后继重定位、core gitlink 与设备 feed 对齐 |

公开设备源码时更新 `porting.toml` 并从 core 执行 `python3 scripts/porting-record.py check --device ../UniXNU-uke`。共享 SoC 与板级资源按[官方迁移约定](https://unixnu.com/porting/migration)划分，组件登记按[组件目录](https://unixnu.com/reference/components)维护。
