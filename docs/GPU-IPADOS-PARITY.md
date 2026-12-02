# iPadOS GPU 优化同步

目标为 Uke／Adreno732／iPadOS27.0.1 24A446。基线为已整合的上游
AdrenoMetal a4f768f、Adreno740 18384cb 和 GopFramebuffer 96c1834。

| 功能 | 默认行为 | 回退 |
| --- | --- | --- |
| 三缓冲 | BackBoard 按名称查找并设置 CA_FORCE_TRIPLE_BUFFERED_LATENCY | ca-triple-buffer=0 |
| 合成唤醒 | 逐屏按单帧周期安排；空闲／异常时间保持系统答案 | ca-free-wakeup=0 |
| Core Image | 默认 CI_ENABLE_MPS=0；显式环境值优先 | ci-mps=1 |
| 全系统缓存 | mobile 编译缓存在插件旁只读公开；应用私有写入、共享读取 | gpu-prime-system=0 |
| GPU 私有池 | gpu-pool=1；从最终空闲范围逐页探测并预留128MiB；剩余页交给VM | gpu-pool=0；gpu-pool-mb=0，或调整1至512MiB |

24A446 元数据确认 CAWindowServerDisplay 的 nextWakeupTime 返回 double，
beginExternalUpdate:usingSoftwareRenderer: 为 void(pointer,bool)。运行时再次核对
方法类型后安装钩子，逐屏关联状态防止内外屏互相影响。macOS 保留显式开启策略。

缓存沿用同用户 worker 的发布、续跑和 BackBoard 热合并。内核将
/private/var/mobile/Library/Caches/org.unixnu.metal 以只读 bindfs 显示在
/System/Library/Extensions/NativeAdrenoMetal.cache，并复用上游 graphics
挂载的 devvp／标签处理。目录所有者、权限、版本／构建身份、哈希及不跟随链接
检查继续生效；既有私有条目随重新发布开放读取。

GPU 池在 VM 采用内存前完成探测，成功探测会清除临时映射，保持 VM 所有权位图
不变。预留失败不向驱动交付整份旧内存表。私有池仍使用上游默认模式1，
用户映射过的池页不重复分配，池耗尽时新请求回退通用VM；
不启用模式2的用户映射页循环利用。

| 验证 | 证据 |
| --- | --- |
| 24A446 方法名称、类型与地址 | ../../uke-artifacts/evidence/2026-11-30-ipados-gpu-parity/quartzcore-abi.json |
| 帧调度边界 | AdrenoMetal bridge/frame_pacing_host.cpp |
| 同时配置缓存写入与worker读取 | AdrenoMetal tools/test-system-cache-config.py |
| 实际预留／采用／pmap函数 | scripts/check-gpu-private-pool.py |
| GPU池分配与系统BO回退 | Adreno740 tests/test_pool.cpp、test_pool_memory.cpp，ASan／UBSan |
| 签名插件、正式kernel／payload与镜像回读 | ../../uke-artifacts/releases/2026-11-30-uke-ipados-gpu-parity/ |

实机验收：待部署后核对桌面／多任务／内外屏、应用冷启动、原神／Phigros／视频，
并采集合成出帧与P50／P95／P99帧时间、缓存命中及池占用。旧配对镜像保留用于回退。
