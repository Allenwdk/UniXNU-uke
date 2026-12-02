# 原神深度／模板复制的无损优化审查

| 维度 | 记录 |
| --- | --- |
| 本板基线 | Xiaomi Pad 7／Adreno732／iPadOS27.0.1 24A446；AdrenoMetal `1e6fcc19fc58ef921babe7544e6fc958042ee9f2`，收尾镜像 `3d2115795a10` |
| 实机证据 | 修复版 `a6523bc6d82e` 大世界正常；优化A `8a3f74726f56`用户完成测试，反馈“流畅度似乎好了一点”；未采集帧时间 |
| 参考仓库 | `brunostjohn/ios-on-switch-lmao`，锁定提交 `f2c3ef23cd3d5e9cac1974bd4ea13f015efa77a3` |
| 目标 | 保持可观察的色彩、深度／模板值、采样结果、别名和同步语义，减少兼容路径的搬运与同步 |

## 实现与主机对照

| 项目 | 当前结果 |
| --- | --- |
| 1：动作／aspect／区域 | 已实现。Load复制旧值；Clear／DontCare只保留舍入渲染带外；Store DontCare不回写；支持晚设置StoreAction |
| 2：跨pass保留 | 已实现。同一命令缓冲内、相同来源视图与level／slice保留组合图像；换搭档、其他编码器、事件、commit前回写；导入／heap／buffer别名存储即时回写 |
| 3：原生feedback | 补丁0093已实现独立对照开关，默认关闭；静态管线位、动态aspect、两面布局及完整渲染边界排序均覆盖 |
| 正确性 | llvmpipe：默认和native两组各37项通过；C接口16轮提前释放与提交完成；三种feedback路径各5轮交错、深度与无符号模板完整颜色SHA-256一致；另有Khronos验证层加载证据且无验证错误 |
| 镜像 | A `8a3f74726f56`、B `f4a69dc4f095`，签名／完整回读通过；默认构建固定A |
| 实机 | A已按当次授权完成四分区写入、设A槽与重启并交还设备，用户完成测试并反馈“流畅度似乎好了一点”；B `f4a69dc4f095`已按当次授权完成四分区写入、设A槽与重启并交还，用户反馈“B似乎更流畅了一点”，帧时间未采集；原可玩收尾镜像保留 |

| 四个渲染过程的固定C接口负载 | 复制命令 | 载荷字节 | 连续复用 |
| --- | ---: | ---: | ---: |
| 原路径：prune=0、continue=0 | 32 | 81,920 | 0 |
| 仅第1项 | 22 | 59,392 | 0 |
| 第1＋2项 | 6 | 18,432 | 2 |

该负载含三次连续pass、一个blit观察边界、最后一次完整Clear与晚Store选择。
另一个四次连续Clear→Load测试从32条降至4条，逐位保留D32和S8。

| 64×48的读清除值→写附件→屏障→跨像素读取 | 快照区域 | 快照载荷字节 | 屏障（depth／stencil） |
| --- | ---: | ---: | ---: |
| shadow | 2 | 30,720 | 19／17 |
| native dynamic | 0 | 0 | 15／15 |
| native static | 0 | 0 | 15／15 |

这些数字来自Linux CPU ICD合成回归。原生路径的主机GPU时间未呈现一致收益；Uke帧时间和GMEM／sysmem对照安排在镜像部署后。载荷字节为aspect有效字节数，不包含缓存行、读写放大和物理总线流量。0093同时修正深度／模板快照原有字节计数为零的问题。

| 启动参数 | 默认 | 用途 |
| --- | --- | --- |
| `m2v-ds-prune=0` | 裁剪开启 | 回退无条件aspect复制 |
| `m2v-ds-continue=0` | 连续保留开启 | 每次pass及时回写 |
| `m2v-ds-feedback=1` | 原生关闭 | 启用深度／模板原生feedback对照 |

[回归与对照证据](../../uke-artifacts/evidence/2026-11-29-genshin-lossless-optimization/README.md)。设备CommandLine为999B；A/B使用插件旁只读标记`NativeAdrenoMetal.ds-feedback`切换native，保持相同二进制、内核参数和内核分片。核心比较脚本为`test-adreno-depth-stencil-compare.py`，C接口计数通过`nmb_command_buffer_depth_stencil_stats`读取。

## 参考实现的实际做法

| 文件／位置 | 源码事实 | Uke适用判断 |
| --- | --- | --- |
| [RangeForms separateZeta](https://github.com/brunostjohn/ios-on-switch-lmao/blob/f2c3ef23cd3d5e9cac1974bd4ea13f015efa77a3/drivers/TegraGM20BMetal/TegraGM20BMetalRangeForms.mm#L158) | 分离depth／stencil仍渲染到组合临时图像；loadDepth／loadStencil依据Load，store依据Store、memoryless和resolve决定 | Uke当前无条件拷入两面、回写两面，可加入按aspect及读写范围的保留判断 |
| [zeta copySeparateZeta](https://github.com/brunostjohn/ios-on-switch-lmao/blob/f2c3ef23cd3d5e9cac1974bd4ea13f015efa77a3/drivers/TegraGM20BMetal/zeta.cpp#L124) | NVIDIA copy engine以分量remap搬运32位深度及模板字节，保留其他分量；仍有同步和复制 | 可参考保持位值的设计。NVIDIA命令与布局需以Adreno后端实现替换；普通Vulkan跨格式图像复制另有格式兼容限制 |
| [PassFusion](https://github.com/brunostjohn/ios-on-switch-lmao/blob/f2c3ef23cd3d5e9cac1974bd4ea13f015efa77a3/drivers/TegraGM20BMetal/TegraGM20BMetalPassFusion.h#L6) | 检查附件身份、level／slice、面积、Store→Load及resolve；资源别名检查用于排除合并冲突，shadow绑定会限制融合 | 可推导出Uke跨相邻pass保留组合图像、按需回写的方案；本轮已实现同命令缓冲内的相邻pass保留 |
| [attachment_order](https://github.com/brunostjohn/ios-on-switch-lmao/blob/f2c3ef23cd3d5e9cac1974bd4ea13f015efa77a3/drivers/TegraGM20BMetal/attachment_order.h#L23)及draw_prepare | 区分ROP写、storage写、sample读取，选择Pixel／Shader屏障；部分不相交区域可省略屏障 | 可参考依赖追踪，不能只删除现有屏障 |
| device_separate_zeta_test | 提交命令顺序测试覆盖载入／存储aspect，以及未载入且未存储的aspect无复制 | 适合加入Uke复制计数与逐像素回归 |

该仓库当前Metal主路径直接发出GM20B命令。组合附件、copy engine及ROP缓存命令属于NVIDIA实现；Uke采用AdrenoMetal→m2v runtime→Turnip。可复用的是状态模型、优化判据与验证方式。

## 当前Uke成本与优先方案

```mermaid
flowchart LR
    A[原深度和模板] -->|每面 经buffer两次复制| B[D32S8组合图像]
    B --> C[渲染]
    C -->|渲染内读取需要时| D[深度快照]
    C -->|每面 经buffer两次复制| A
```

优化前每个分离附件pass固定前后共8条复制命令；其中拷入覆盖两面最小完整尺寸，即使Clear也复制，以保留渲染区外可能被采样的旧值。快照另按已知有效区域复用，屏障后失效，不是每次纹理绑定都无条件复制。

| 优先级 | 无损候选 | 必须保持的条件 | 验证 |
| --- | --- | --- | --- |
| 1 | 按aspect、Load／Clear／DontCare和实际采样区域跳过拷入；不需要保留的Store DontCare省回写 | 完整覆盖或正确维护区外值；清除带、未写像素、memoryless、late StoreActionUnknown／resolve语义 | Clear／Load／DontCare组合；部分区域与区外采样；复制计数 |
| 2 | 跨相邻pass保留组合附件为最新版本，延迟原纹理回写；相同pair可消除中间往返 | 原纹理被采样／blit／CPU读、换搭档、别名访问、跨队列同步前必须物化；depth／stencil分别追踪版本与脏区域 | 跨pass、换搭档、CPU回读、视图、别名、事件同步及早释放 |
| 3 | 原生深度／模板feedback loop，减少读快照 | runtime补齐depth／stencil管线标志、动态aspect、布局、深度写入和采样间屏障；保持同draw所需语义 | 读清除值、读前次draw、同像素／跨像素、depth／stencil写入，Uke帧时间及GMEM／sysmem对照 |
| 4 | 对兼容的真实布局使用直接aspect复制或Adreno专用位搬运，减少buffer中转 | Vulkan格式兼容与公开接口、元数据／压缩和缓存一致性，逐位回读 | D32／S8与D32S8往返，未选aspect保留、行距、子区域、特殊深度值 |

第2项为结合参考实现的融合规则提出的Uke设计推断，并非该仓库已经提供可直接移植的通用跨pass零拷贝实现。

## Adreno feedback loop的性能取舍

当前锁定Turnip源码包含 `EXT_attachment_feedback_loop_layout` 与dynamic state，`tu_cmd_buffer.cc`在静态或动态feedback loop涉及采样纹理时会设置disable_gmem，转sysmem。故原生feedback loop是保持渲染语义的候选，优先通过同场景帧时间与带宽测试决定启用范围。m2v现有静态管线flag只覆盖颜色，Uke0092有意让深度读取走shadow。

Vulkan动态渲染当前要求同时绑定的depth／stencil使用相同imageView（VUID 06085）。通过view直接绑定两个独立VkImage不能代替组合附件；长期零复制方向需要统一backing加按需物化，并维护所有外部观察路径。

| 结论 | 状态 |
| --- | --- |
| 保持画质／精度及正确性的降开销方案 | 有，优先做动作／区域感知及跨pass保留 |
| 全场景额外开销为零 | 当前未建立；原生feedback loop也有GMEM取舍 |
| 已落实代码 | 动作／区域裁剪、同命令缓冲内连续保留；native仅对照开关 |
| 实机性能 | 待固定场景、分辨率及画质测量帧时间P50／P95／P99、复制字节、GPU时间和功耗 |

## 共用存储实现：与普通渲染对照

| 维度 | 当前结果 |
| --- | --- |
| 源码 | AdrenoMetal `5bd0467ee6b4e16315a8bef42586c324ca5bca42`；运行时补丁0094 |
| 分配 | 独立Private、2D、单level／单layer／单采样D32和S8先保留逻辑描述；首次配对使用共用一张D32S8，分别建立深度／模板采样视图 |
| 初始化 | 沿用运行时新图像全零约定；首次Load与部分Clear均可直接选择共用存储，区外零值逐位验证 |
| 后续使用 | 渲染、原地采样、单aspect渲染、blit、跨命令缓冲均直接沿用权威图像；无需回写独立原图 |
| 一致性 | 首次GPU使用、公开view或参数缓冲导出后，物理存储固定。更换搭档或已独立使用的纹理走复制回退；保留描述符索引、别名与反序提交语义；公开view持有父级descriptor grants，关闭purge时也覆盖父对象释放后的后续分配 |
| 管线／视图 | D32逻辑aspect保留D32采样与复制单位，Vulkan view仍为D32S8；同图像／子资源的附件使用一个组合view；单深度／单模板管线缓存物理格式变体 |
| 默认／回退 | 共用存储默认开；`m2v-ds-shared=0`或旁置只读标记`NativeAdrenoMetal.ds-shared-disabled`首字节1恢复旧分配，0复位为共用；每包显式写值以覆盖持久Data。新候选沿用B的原生feedback标记 |
| 回归 | 默认快照／原生反馈各39项；旧C接口16轮保持6条／18432B；Khronos验证层与同步验证请求下无验证错误 |
| 实机 | B用户反馈“似乎更流畅一点”；C `0e71ec69b7f7`已完成签名与完整回读，默认输入固定；已按当次授权完成四分区、设A槽及重启并交还；用户反馈“还行吧，感觉没啥变化”，相对B无明显主观流畅度变化；实际共用／回退覆盖率和帧时间未采集 |

```mermaid
flowchart LR
    D[逻辑D32] --> P[权威D32S8图像]
    S[逻辑S8] --> P
    P --> R[直接渲染]
    P --> V[按aspect原地采样]
    P --> B[直接blit]
```

| 相同64×48、16个pass／4次提交 | 兼容复制命令 | 载荷字节 | 深度／模板SHA-256 |
| --- | ---: | ---: | --- |
| B：独立附件＋跨pass保留 | 28 | 215,040 | 一致 |
| 共用存储＋原生feedback | 0 | 0 | 一致 |
| 普通组合D32S8附件 | 0 | 0 | 一致 |

该对照只统计兼容层新增搬运，正常渲染的附件读写仍存在。主机ICD为llvmpipe；深度与模板采样另有C接口实际绘制逐像素验证，原生feedback时快照也为0。[完整证据](../../uke-artifacts/evidence/2026-11-29-genshin-shared-storage/README.md)。

当前直接路径覆盖首次配对的同尺寸独立Private单采样D32／S8。heap／导入、已独立使用的纹理、换搭档和其他尺寸／层级继续走已验证的按需复制路径。

## 规范依据

- [Vulkan VkRenderingInfo：depth／stencil imageView要求](https://docs.vulkan.org/refpages/latest/refpages/source/VkRenderingInfo.html)
- [Vulkan attachment feedback loop](https://docs.vulkan.org/features/latest/features/proposals/VK_EXT_attachment_feedback_loop_layout.html)
- [Vulkan vkCmdCopyImage：格式与aspect规则](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdCopyImage.html)

后续全局可行性研究见[全局零额外复制](GPU-ZERO-COPY-FEASIBILITY.md)：原生分离平面绑定有明确源码依据，当前只完成宿主发命令字段探针；通用接口、GPU验证和特殊布局仍须逐项实现。
