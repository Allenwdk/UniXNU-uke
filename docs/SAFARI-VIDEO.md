# Safari 与哔哩哔哩视频播放

当前默认使用 Iris 硬解码模式 2，AdrenoMetal 已固定视频表面复用修复 `975462f5c700b58dd61fe57ff772ef69fe9b6824`。默认镜像 `9d2cd47226dd` 关闭额外诊断；同修复诊断变体为 `57f89b06c206`。构建、主机回归和镜像回读通过。用户初步确认播放正常；启动 `6F4A5BB4-7A6E-404E-8CF1-02CE411022CE` 的哔哩哔哩前台播放一分钟采样中，BackBoard 约 196 MiB、App 约 372 MiB、解码／播放服务约 50／46 MiB，wired 约 1.894 GiB，压缩与 swap 为零。

| 路径 | 已定位问题 | 当前修复 |
| --- | --- | --- |
| Safari GPU | 客户端 NV12／P010 导入错误进入强缓存 | 所有 iPadOS 进程的视频导入使用弱缓存 |
| BackBoard | 缓存映射一直持有 IOSurface 使用计数，帧池持续申请新表面 | 合成占用跟随实际 GPU 命令完成归还 |
| 异步 YCbCr | 转换须在源帧复用前结束读取 | 成对回调与 RAII 租约保护在途源映射，失败路径配平 |

```mermaid
flowchart LR
    A[缓存纹理] --> B[旧实现保持表面在用]
    B --> C[帧池不断新建表面]
    C --> D[GPU 纹理与导入增长]
    D --> E[映射失败与黑屏]
    F[修复：计数只覆盖 GPU 在途] --> G[完成帧重新进入帧池]
```

## 实机基线

设备为 Xiaomi Pad 7／SM7675，iPadOS 27.0.1／24A446。日志 `55FC3F57-2057-3B83-A459-D80BF5F3ABC8` 对应内嵌 `com.apple.kernel`，顶层 fileset UUID 为 `773FC6BE-D512-B809-255B-A5B30AF353AD`；此前将这两种 UUID 直接比较并判断版本不同的记录已校正。

| 启动 UUID | 配置／场景 | 证据结论 |
| --- | --- | --- |
| `4B9458D8-D0EC-470D-8196-6912EFD24AEE` | Iris 关闭，Safari bilibili.com | 两分钟内七次 WebKit GPU highwater；重建后图像缓冲区 IPC 校验失败 |
| `203B958E-2AAC-424F-8408-E52F8D76EA1A` | Iris 模式 2 | Safari 两轮硬解 399／399、243／243 帧，零错误，GPU 仍超限；App 流畅后黑屏。wired 达约 7.43 GiB，退出 App 后约 1.38 GiB |
| `3DAEB164-4C0C-4899-9545-39C926FDADA3` | 模式 2、diag=1 | BackBoard private 达 4,724,228,096 字节，导入 1,114 个／1,764,503,552 字节；前端强缓存 7 个／158 MiB；映射返回 KERN_NO_SPACE |

工作区完整证据分别位于 `uke-artifacts/evidence/2026-11-29-safari-video/`、`2026-11-29-iris-playback-black/`、`2026-11-29-video-memory-diag-live/`。旧 `YC img` 栏位为 bridge 零占位，本次内存归因采用 MEM2 和内核 owner 计数。

## 验证与验收

| 验证 | 结果 |
| --- | --- |
| 生产前端导入／命中 Linux 回归 | 新版通过；旧版八组 NV12／P010 客户端与 render-server 组合均失败 |
| bridge 主机回归 | 32 通过，包括 10,000 帧租约复用、失败回收、交叠完成与 YCbCr seed 刷新 |
| iPadOS 27 插件 | 编译、PAC 边界与 4 KiB 签名通过 |
| macOS 27 Rust bridge | 类型检查通过 |
| 正式构建与回读 | kernel、默认 payload、诊断 payload 通过；原组件、内核分片、m2v／Turnip 版本保持配对 |
| 实机修复验收 | 用户初步确认播放正常；App 一分钟内存采样稳定，15 个六秒窗口零显示丢帧。seek、清晰度切换及更长播放继续验收 |

默认构建保留 `uke-video=2 diag=0 gpu-trace=0`，addon／trust 已固定修复版。回退模式 2 镜像为 `f03bcbefeecc`。候选和详细验证位于工作区 `uke-artifacts/releases/2026-11-29-uke-video-surface-recycle/`。

本次验收原始数据位于工作区 `uke-artifacts/evidence/2026-11-29-video-surface-recycle-acceptance/`，测量窗口为 2026-11-29 19:10:31～19:11:31（UTC+8）。
