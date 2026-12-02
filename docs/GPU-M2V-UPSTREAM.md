# metal2vulkan 上游集成

| 项目 | 当前候选 |
| --- | --- |
| 平台 | Uke／SM7675／Adreno 732，iPadOS 27.0.1 24A446 |
| 原始上游 | steelbrain development `89fb4207967f7a354d3ae96b9d5f09d3ba852ad4` |
| 本地合并 | `28b527f390dd1d74e9f58d1b92053a6bbc0fa8d4`；保留 UniXNU `87a869f7` 五项原生接口与入口返回修复 |
| Metal 消费端 | AdrenoMetal `52b82284177423eb225820e08a5a46be974bf793`；24 项补丁迁移及 0097 状态／屏障／诊断接口适配 |
| 缓存 | semantics 2310、artifact 599、runtime 2551；Runtime ID 按最终源码树生成，旧缓存使用独立身份 |
| Mesa | `85fda3b3`，保留当前 Darwin、私有 native-split DS 和 worker QoS 补丁 |
| 配套 | 官方 UniXNU、AdrenoMetal、Adreno740、GopFramebuffer、DarwinBoot 等最新 main 已包含于本地历史；ArmCpu 休眠／GIC 更新另行处理 |
| 构建与回读 | 无额外参数 kernel／payload、4 KiB 签名、trust与完整镜像回读通过；镜像 `245f2c91a8cb` |
| 硬件 | 待部署后验收 |

## 主要集成点

```mermaid
flowchart LR
    A[steelbrain 89fb4207] --> M[保留 UniXNU 历史的合并]
    U[UniXNU 87a869f7] --> M
    M --> P[25 项精确消费端补丁]
    P --> B[arm64e bridge 与 Metal 插件]
    T[Mesa 85fda3b3 与既有补丁] --> B
    B --> I[配对 addon 与 owner trust]
    I --> K[默认 kernel 与 payload]
```

| 行为 | 集成方式 |
| --- | --- |
| 共享内存一致性 | 保留新版 coherence 区间、flush／invalidate 和旧只读导入拒绝路径 |
| 原生显示 | 保留末次提交后调度；退休时同时释放新版 descriptor sets 与原生显示状态 |
| 模板逐位绘制 | 绘制后使消费端动态状态缓存失效，下一 draw 重新设置深度／模板与 reference |
| 屏障 | 保留新版屏障分类，原消费端 profiling 与 manifest 记录沿用正确类别 |
| metallib 2.2 | 使用上游无 MDSZ／无扩展头解析；保留 0089 section 边界及损坏输入回归 |
| 队列与资源 | 保留未提交 reservation 释放、独立 DS 两图驻留和 GPU 完成前的 lease |
| 调度 | 保留 worker-start 回调和交互 QoS，CPU／KMD／Turnip 基线不变 |

## 验证与回退

验证证据在工作区 `uke-artifacts/evidence/2026-12-01-m2v-upstream/`，镜像在 `uke-artifacts/releases/2026-12-01-uke-m2v-89fb4207/`。公开源码只保存接口和结果记录，缓存、输入和二进制留在本机。

完整 golden 表重生成依赖 macOS `metal-as`；Linux 保留上游表并记录该项待验证。普通回归通过 nextest 进程隔离执行，消费端 fixture 单独适配紧凑资源门槛与已记录开关。

回退镜像为 `2026-12-01-uke-keyboard-edge-reads`，其配对 addon／trust 保留。部署后验收桌面／应用切换、原神独立深度模板、微信／Phigros、视频和键盘触摸板；每次刷写单独取得当次授权。

## 当前验证结果

| 检查 | 结果 |
| --- | --- |
| 上游回归 | nextest 3,636 项通过，25 项跳过；全目标 clippy 通过 |
| 消费端 | 252 项；bridge 41 项；验证层下队列释放和 C ABI 16 次完成通过 |
| Turnip 私有 DS | 10 类拒绝无分配／录制，3 组独立地址与清理通过 |
| 编译 | iOS／macOS arm64e 类型检查、正式 iOS bridge／插件、PAC、4 KiB 签名、Rustdoc和接口检查通过 |
| 镜像 | `245f2c91a8cb`，69,369,856字节；Runtime ID `ac6b392a253dd78151b045841b40951b` |
| 默认内核输入 | 保留工作区已有 `0982c0d` 键盘协议元数据取证。默认重建的5个键盘函数布局变化已记录，归一化局部kalloc行号后的接口符号集合保持 |
| 完整回读 | 内核分片、ADT、text fixups、插件代码页、匹配owner trust通过；原boot／Turnip／Data seed／SSC完整性结果复用 |

## 应用切换调度策略修复候选

用户报告上游合并镜像 `245f2c91a8cb` 应用切换再次变卡。旧 worker-start QoS 修复仍在源码和包内机器码中。用户配合切换的调度采样及多组线程栈符号匹配显示：编码线程1369主要优先级54，runtime提交1355／完成1356／分配1354／回收1353主要37。

编码线程继承了CoreAnimation的Mach时间约束／固定调度策略；runtime只请求QoS。AdrenoMetal `c9421e8` 在编码线程继承参考策略后，将同一策略应用到四个runtime工作者。Mach线程权利数量固定，死线程替换，设置失败重试；普通应用不注册此回调。Rust源码、m2v、Turnip及Runtime ID保持。

记录在工作区 `uke-artifacts/evidence/2026-12-01-m2v-qos-recheck/`；原始采样含丢失标记，统计已剔除不完整区间。新候选完成后需部署验证工作者实际优先级及应用切换表现。

策略修复候选 `d453fd276e7c` 已通过默认kernel／payload和完整镜像回读，签名／trust配对通过，内核与上一镜像一致；默认addon与owner trust已固定。实机待验收。

2026-12-01，用户授权部署 `d453fd276e7c` 后确认“流畅了”，应用切换主观验收通过。修复后的线程优先级数值未重新采样。
