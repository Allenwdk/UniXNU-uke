# Wi-Fi 扫描结果接口

Uke 的 iPadOS 27.0.1（24A446）通过 Apple80211 请求普通扫描（11）、beacon 缓存（390）和当前网络（103）。三条路径使用 `package/WifiScanResult.h` 的完整记录，由 `WifiNet.cpp::fill_result()` 填写。

| 字段 | 偏移／大小 | 语义 |
| --- | --- | --- |
| 完整记录 | 2280 字节，`0x8e8` | 按请求缓冲区长度复制 |
| SSID 长度 | `0x60` | 真实网络名称长度 |
| `age_ms` | `0x84` | 驱动快照的真实年龄，毫秒 |
| IE 长度／数据 | `0x8a`／`0x8c`，最多 2048 字节 | 按请求容量截断，短缓冲区内的长度与内容一致 |
| 最后发现时间戳 | `0x8d0`，64 位 | 连续时钟纳秒值减去 `age_ms × 1000000` |

时间源为 `mach_continuous_time()`，经过 `absolutetime_to_nanoseconds()` 转为纳秒。时间戳在交付结果时生成，计算包含系统休眠。当前网络、普通扫描和缓存均保留真实年龄；结果过期过滤继续由已有缓存策略执行。

结构及填写函数复用 sheng 提交 `a8809a761b5286da0d5fc698b43e1ea4090cfeaf` 的完整实现。Uke 旧记录为 1164 字节，返回时尾部时间戳为零，CoreWiFi 将刚扫描到的网络按开机时长计龄。2026-11-30 配对启动 `496C4DCDA0034EC89BE9EED3DFB264A4` 已载入 3 个保存网络并发起开机自动连接，存在 691 条按 maxAge 过滤和 83 条全部扫描结果过滤的记录。

| 回归入口 | 检查范围 |
| --- | --- |
| `python3 scripts/check-wifi-scan-result-host.py` | 上游结构、字段偏移、时间戳、长 IE 与短缓冲区，19 项 |
| `python3 scripts/check-uke-wifi-scan-result.py` | 提取生产代码，验证普通扫描、缓存、当前网络、缓冲区边界、过期与连续时钟，13 项 |
| `python3 scripts/check-uke-wifi-association.py` | 关联请求、凭据、切网、完成事件和关机断链 |

默认构建入口为 `./unixnu build kernel`、`./unixnu build payload`；构建报告记录 `WifiNet.cpp` 和 `WifiScanResult.h` 的源码哈希。开机自动连接验收对应 vendor_boot `9c5b8a4edc4c8438f72b32130f3553f46409757c7b5506cd813be7304d0f38b4`，源码 `bf56c18b4007e299ba1a944e50e2073f8e80d811`；2026-11-30 用户确认“进桌面一会儿后连上WiFi了”。

## RSSI 范围与自动连接门槛

24A446 的 wifid 在设备初始化时查询 `APPLE80211_IOC_RSSI_BOUNDS`（106），长度为 16 字节。IO80211 将四个 32 位字段解析为版本、`RSSI_MIN`、`RSSI_MAX`、`RSSI_THRESHOLD`。Uke 返回 `{1, -127, 0, -80}`，范围与 `nw_bss_info.signal_dbm` 的有符号 dBm 数据一致。能力查询在未关联时也可用。

| 环节 | 原厂控制流与实机证据 |
| --- | --- |
| 默认值 | wifid `+0x77e8c` 初始化门槛为 `+7`；只有范围查询成功且返回 `RSSI_THRESHOLD` 后才更新 |
| 缺口 | `de8846af7349` 启动 `9D0570C27FA94FD18FC61F80F974C8DE` 对 106／16 字节返回 102，用户反馈仍未自动连接 |
| 时间戳修复 | 同启动 60 条自动连接扫描成功、34 次匹配到保存网络；扫描年龄为数百毫秒并带非零时间戳 |
| 剩余阻塞 | 34 次以 `Below minimum RSSI threshold` 拒绝 −14～−26 dBm 热点 |
| 比较 | wifid `+0x116d60` 按有符号值比较候选 RSSI 与门槛；负 dBm 小于默认 `+7` |
| 修复验收 | `9c5b8a4edc4c` 部署后进入桌面一会儿自动连接 Wi-Fi，用户已确认 |
| 接口 | 同版 IO80211 UUID `62EAFCDCE8E13CC68B5A68A552BAD6D1` 的 106 分支为 16 字节，偏移 4／8／12 分别进入三个 RSSI 字典项 |

`python3 scripts/check-uke-wifi-rssi-bounds.py` 提取生产接口检查 19 项，包括范围、边界、短缓冲区、符号和强／弱信号门槛。带 `--wifid /path/to/original/24A446/wifid` 时，另执行 8 组原厂比较指令回放：默认 `+7` 重现强信号拒绝，`-80` 接受强信号并拒绝低于门槛的网络。
