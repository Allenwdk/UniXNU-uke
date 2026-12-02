# 原神黑屏与 watchdog 退出

**当前状态：大世界实机验收通过，收尾部署完成。** 2026-11-29用户确认修复版 `a6523bc6d82e`“大世界没问题”；随后当次授权部署无临时队列采样版 `3d2115795a10`，四分区写入、A槽和重启命令全部成功。默认addon／trust和feed固定AdrenoMetal `1e6fcc19fc58ef921babe7544e6fc958042ee9f2`，36项回归、构建签名及镜像回读通过。


2026-11-29，用户报告原神启动黑屏，随后闪退，并授权用命令重新打开抓日志。通过 USB 保存 unified log、两份崩溃报告及重新启动的 stdout/stderr；启动命令为 `pymobiledevice3 developer dvt launch --no-kill-existing --stream com.miHoYo.Yuanshen`。

| 身份 | 记录 |
| --- | --- |
| 设备／系统 | Xiaomi Pad 7，iPadOS 27.0.1／24A446 |
| 启动 UUID | `52B2EBC6-36B1-4C83-A59F-12434F2AF817` |
| 运行中插件 UUID | `03fdc193-d33a-391d-a0bd-485c66c01a08`，与 Phigros 修复发布包内插件逐项 UUID 对齐 |
| 对应发布 | `2026-11-29-uke-phigros-retirement-lock`，镜像 `8b6bf1f1a26f`，AdrenoMetal `732ee4e` |
| 原神 PID | 前两次 1439、1572；命令重开为 1970 |

## 实机证据

| 时间（UTC+8） | 事件 | 解释 |
| --- | --- | --- |
| 19:36:27 | `[adreno recovery] hang #1`，`reason=2`，恢复 `status=0 replay=6`，SMMU `fsr=0 far=0` | 本启动较早的 GPU hang／恢复记录 |
| 19:47:25 → 19:48:35 | PID 1439 启动后被 watchdog 结束 | `FRONTBOARD 0x8BADF00D`，`scene-update` 超过 10 秒 |
| 19:48:55 → 19:53:05 | PID 1572 黑屏后被 watchdog 结束 | 相同超时及相同 Unity 渲染线程阻塞栈 |
| 19:53:52 | 命令重开 PID 1970 | 启动 stdout/stderr 已捕获 |
| 19:53:54 | `Failed to create /var/tmp/m2v/ir3 ... Permission denied` | IR3 磁盘 shader cache 被关闭 |
| 19:53:56 | 多个 `has no vertex shader`、`There are no subshaders`、`Shader is not supported on this GPU` | 涉及 BlitToDepth／MSAA、Internal-MaterialDepth、MiHoYoSSSDiffusion、ScreenSpaceShadows、MiHoYoScreenSpaceGrass 等 |
| 19:53:56.298 | 最后一条 ComputeShader 编译完成记录 | 此后本轮控制台输出停止推进，PID 1970 仍存活 |

## 阻塞链与源码对照

```text
主线程：CADisplayLink → 游戏内部 → dispatch_semaphore_wait
                                   ↓ 等待渲染工作
UnityGfxDeviceWorker：游戏内部 → NativeAdrenoMetal nmb_command_buffer_new+52
                                   ↓
                            插件偏移 0x95f63c → pthread_cond_wait
```

两份报告的渲染线程一致。发布包插件 UUID 匹配崩溃报告；反汇编确认 `nmb_command_buffer_new+52` 的前一条调用进入 `0x95f4d8`，等待点 `0x95f63c` 位于命令缓冲数量与队列上限比较后的条件变量路径。对应 bridge 的 `nmb_queue_new` 创建最大 64 个命令缓冲的队列；运行时 `CommandQueue::command_buffer` 在 `live.count >= max` 时等待 `room`，退役／释放后唤醒。

**当前定位：Unity 创建下一份 Metal 命令缓冲时等待队列名额，主线程随之等待，最终触发界面 watchdog。待查：哪些命令缓冲仍占用名额，以及提交、完成或释放路径为何未继续推进。** Shader 兼容报错与缓存权限问题作为同次独立观测保留。

原神启动后的已采日志未见新的 GPU hang 或 SMMU 页故障；19:36 的 hang 单独按时间关联。实机报告、原始输出和反汇编为证据，队列名额耗尽由等待分支与源码对照推定，尚未读取队列内存计数。

| 证据 | 文件 |
| --- | --- |
| 两次退出原因、主线程与渲染线程 | [崩溃报告](../../uke-artifacts/evidence/2026-11-29-genshin-black/crashes/)、`crash-summary.json` |
| 命令启动的完整控制台 | `launch-console.log` |
| 图形错误摘录 | `graphics-errors.txt` |
| 两轮 USB 系统日志 | `syslog-live.log`、`syslog-relaunch.log` |
| 历史日志与解码 | `device.logarchive/`、`history-focus.jsonl`、`decode-summary.json` |
| 发布包插件参考与反汇编 | `NativeAdrenoMetal.reference`、`command-buffer-disassembly.txt` |

本阶段完成取证和定位，未修改运行时源码。

[完整本机证据目录](../../uke-artifacts/evidence/2026-11-29-genshin-black/README.md)

## 队列清理候选

| 项目 | 当前结果 |
| --- | --- |
| 本地 AdrenoMetal | `7bbdb8466bd0f6d60d456a98fdfe37440e7daabe` |
| Runtime ID | `a09471006bd20ebd2176d3d04290a308` |
| 源码复现 | 旧 release 路径第一轮 enqueue／释放后残留一个命令缓冲，后续名额会持续占用 |
| 修复 | 最后释放前端对象时，只撤销尚未提交的 FIFO 预留；已提交工作、顺序及回调保持原路径 |
| 回归 | llvmpipe 独立进程队列测试 9 项通过；bridge 32 项通过；didSchedule／disown 两组 monitor 回归通过 |
| 目标构建 | iPadOS arm64e 插件编译、PAC 重写、4 KiB 签名通过；正式 kernel 与验收基线相同 |
| 镜像 | `ecde81471f1e`，默认 kernel／payload 及压缩 FAT／ADT／内核分片／GPU addon／trust 回读通过 |
| 实机 | 待当次部署授权及原神游玩验证 |

[最小复现与测试证据](../../uke-artifacts/evidence/2026-11-29-genshin-queue-fix/README.md) · [候选发布目录](../../uke-artifacts/releases/2026-11-29-uke-genshin-queue-discard/)

## 队列修复实机与背景渲染修复

| 阶段 | 证据与结果 |
| --- | --- |
| 队列版部署 | 当次授权后，四个 boot／vendor_boot 分区、A 槽、重启成功；镜像 `ecde81471f1e`，启动 UUID `F10C3A84-2863-4C1A-9BF1-9A5486A3980F` |
| 用户实测 | 先见隐私同意弹窗，随后见登录弹窗；游戏背景仍黑 |
| 持续推进 | PID 336 超过八千次创建／enqueue／释放，九次 commit 与 completed 配对；未再停于64名额 |
| 渲染拒绝 | PID 481 的完整 stderr：ASTC6x6 LDR／sRGB 纹理创建被拒，RenderPass DepthStencilViews 与 RenderPipeline DepthStencilFormats |
| 第二版源码 | AdrenoMetal `9e64db10cebf11edccba7da82e14ec1797a2cfd6`；压缩纹理 Unknown usage 限于采样及视图，独立32位深度与8位模板由 D32S8 中间附件和 GPU 分面复制承载 |
| 第二版主机验证 | bridge 34项；真实Vulkan深度／模板绘制回读、局部清除带与带外像素；实际C ABI fallback、绑定、调用方先释放与16次完成全部通过 |
| 第二版构建 | arm64e编译、PAC重写、4KiB签名通过；Runtime `b4d5d08ceee45cd6a8d30bec5dafd91b`，默认addon／trust及设备feed已固化 |
| 第二版镜像 | `864e03ce1df5`，默认构建与压缩／FAT／ADT／两段内核／GPU addon／trust／SSC 回读通过 |
| 第二版实机 | 待当次部署授权与正常游玩验收 |

[同次实机证据](../../uke-artifacts/evidence/2026-11-29-genshin-queue-discard-live/README.md) · [渲染修复产物](../../uke-artifacts/releases/2026-11-29-uke-genshin-render/)

## 第二版实机与第三版候选

| 项目 | 结果 |
| --- | --- |
| 第二版部署 | `864e03ce1df5`，四分区、A槽、重启成功，启动 `4EF9C398-73C1-480F-96C0-C5BC2690C429` |
| 用户反馈 | 登录成功、显示部分场景，仍闪烁黑屏并卡住 |
| 错误变化 | 原深度／模板创建拒绝未再出现；ASTC资产分配和 Draw AttachmentRead 仍拒绝 |
| 分配取证 | Unity在 `0x10f070424` 设置usage=5（ShaderRead | RenderTarget）；仅处理Unknown用途的0091未覆盖该调用 |
| 第三版源码 | AdrenoMetal `addfd080f99cfd3c34642c0e4646af6ce1919c73`；压缩采样资产保留Metal元数据但底层不请求附件用途；单采样深度／模板读取使用GPU快照，复制按aspect拆分 |
| 回归 | 36项通过，包括深度读取清除值、绘制后屏障刷新、压缩BC1块往返及真实附件使用拒绝；旧runtime准确复现AttachmentRead；C ABI16次完成通过 |
| 第三版构建 | arm64e编译、PAC重写、4KiB签名通过；Runtime `896c479ee3e39192f8d8f50bcbcacf89`，默认addon／trust固定第三版 |
| 第三版镜像 | `a6523bc6d82e`，默认kernel／payload、签名和完整镜像回读通过 |
| 实机 | 待当次部署授权与正常游玩验收 |

[同次证据](../../uke-artifacts/evidence/2026-11-29-genshin-render-live/README.md) · [第三版产物](../../uke-artifacts/releases/2026-11-29-uke-genshin-feedback/)

## 第三版稳定加载与诊断清理

| 项目 | 当前结论 |
| --- | --- |
| 部署与启动 | 第三版 `a6523bc6d82e` 四分区、A槽和重启成功；启动UUID `1CEECA35-EE53-4C2E-8293-B69FFCB9255B` |
| 用户反馈 | 画面稳定、可操作，资源完成后用户确认“大世界没问题” |
| 报错变化 | 本轮stderr内ASTC分配和Draw AttachmentRead拒绝均消失 |
| GPU事件 | 启动135.418秒一次reason=2恢复，status=0、replay=11，SMMU fsr／far均0，事件后App继续运行 |
| 大世界验收 | 2026-11-29用户确认通过 |
| 收尾源码 | AdrenoMetal `1e6fcc19fc58ef921babe7544e6fc958042ee9f2` 移除临时队列日志，保留修复与回归；36项测试通过 |
| 默认配置 | `diag=0 gpu-trace=0`；配对addon／trust及设备feed固定收尾版 |

[第三版实机证据](../../uke-artifacts/evidence/2026-11-29-genshin-feedback-live/README.md) · [收尾版](../../uke-artifacts/releases/2026-11-29-uke-genshin-clean/)

收尾版 `3d2115795a10` 默认kernel／payload、arm64e签名及完整镜像回读通过；Runtime保持 `896c479ee3e39192f8d8f50bcbcacf89`，内核分片与Turnip不变。默认addon／trust和设备feed已固定；收尾版已按当次授权完成四分区写入、A槽与重启。
