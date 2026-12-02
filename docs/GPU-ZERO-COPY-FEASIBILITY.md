# 全局零额外复制可行性

| 维度 | 结论 |
| --- | --- |
| 原神常用tiled D32＋S8分离附件 | 有明确的原生分离绑定路线，可消除“已独立使用／换搭档”触发的合并与回写；下一门禁为驱动原型与Adreno732实机 |
| 任意Metal资源、任意外部布局均0搬运 | 当前栈不支持统一实现；线性深度渲染、格式／行距、外部存储绑定等需要布局约束、另行实现或保留物化 |
| 当前验证层级 | 原生私有ABI v1已实现于AdrenoMetal `8a9e3dcfb15e4ea8c0f79d0d0c97a56c4580cdd6`及Mesa记录补丁；实际query／begin／cleanup宿主契约通过，旧路径40项通过，Turnip arm64e编译通过；原生GPU资格待验 |
| 设备与输入 | Xiaomi Pad7／SM7675／Adreno732／iPadOS27.0.1 24A446；AdrenoMetal `5bd0467ee6b4e16315a8bef42586c324ca5bca42`，Rust bridge `e3009fb70273a3c5e15c93f98f27c9cab012940f` |
| Mesa | `85fda3b36405bcaea8bffc64aa4f2651dc90770d`，工作树diff `04ee01583de1c362d5749351d396650b1ad4b7bd533c9c36a20981b5f9fcbc6a`，与C包profile相同 |
| 当前设备 | 保持C `0e71ec69b7f7`；用户反馈相对B体感无明显变化。D资格包 `647c8d717217`已构建／签名／回读通过，默认构建输入固定D，D已按当次授权完成四分区、设A槽和重启并交还；用户反馈D“流畅了一些”，帧时间及实际回退率未采集；近期日志未取得可读原生自检结果，实际调用及回退覆盖率仍待核对 |

本页的零拷贝指消除兼容层新增的像素搬运：分离附件合并／回写、读取快照、布局适配临时图像。正常绘制、应用主动blit／resolve、GMEM加载／存储、CPU缓存维护仍分别计量。

## 1. 关键发现：D32S8本来就是两个平面

| 锁定源码 | 源码事实 | 对方案的意义 |
| --- | --- | --- |
| Mesa `tu_image.cc:36`／`:51` | D32S8分成Z32_FLOAT和S8_UINT两个FDL平面 | 两面的像素本来独立存储，并非必须在同一交错像素里 |
| `tu_image.cc:312` | 分别生成depth／stencil base、pitch、layer stride；当前都来自同一image的iova | 可以设计非拥有的配对描述，把两面的来源分别指向原图 |
| `tu_cmd_buffer.cc:760` `tu6_emit_zs` | 分别写RB_DEPTH_BUFFER_BASE／PITCH／ARRAY_PITCH和RB_STENCIL_BUFFER_BASE／PITCH／ARRAY_PITCH；模板设置separate_stencil | 发命令阶段具有独立字段，未要求两面地址相邻 |
| Adreno寄存器XML `a6xx.xml:2487`／`:2524` | 深度、模板BASE均为独立reg64，64字节对齐；A7xx模板还有独立tilemode字段 | 支持继续研究跨BO直接绑定；pitch、格式、tile、元数据仍须匹配 |
| `fd6_layout.c:165` | D/S所有mip保持tile_all | 研究从正常optimal/tiled来源开始，避免把线性字节存储当作相同布局 |

宿主探针直接提取锁定的`tu6_emit_zs`函数，用外围状态／命令录制替身运行。深度地址固定`0x1200000000`，模板依次为`0x3400000000`、`0x5600000000`、`0x7800000000`，并分别改变模板pitch／array pitch；记录的深度字段保持不变、模板字段按输入变化。禁用附件分支也通过。

证据：[探针结果](../../uke-artifacts/evidence/2026-11-30-global-zero-copy/zs-emitter-probe.json)、[输出](../../uke-artifacts/evidence/2026-11-30-global-zero-copy/zs-emitter-probe.log)、[可重跑脚本](../../uke-artifacts/evidence/2026-11-30-global-zero-copy/probe-zs-emitter.py)。这是字段选择验证；像素结果、BO驻留及硬件访问正确性留给原型门禁。

## 2. 限制主要在哪里

| 层 | 当前约束 | 所需改变 |
| --- | --- | --- |
| Vulkan标准动态渲染 | `VkRenderingInfo` VUID06085要求同时使用的depth／stencil绑定同一个imageView | 普通Vulkan调用继续遵循规范；原生分离附件采用明确协商的私有驱动接口 |
| Turnip动态渲染入口 | `tu_cmd_buffer.cc:8210`取一个common_info，再存入单个DS附件槽 | 保留两个来源及各自Load／Store／Clear，不能丢掉模板来源 |
| m2v运行时 | `Pass`拒绝不同DS附件view；`targets()`在存在depth时省略stencil | 原生分离分支分别追踪两个图像、子资源、布局、访问与退休所有权 |
| LRZ／UBWC | LRZ依附深度原图；标志缓冲、压缩状态与平面描述不是可忽略信息 | LRZ／UBWC随深度来源走；模板使用自身FDL描述。原型隔离测试后恢复完整优化验证 |
| 清除、GMEM加载／存储、resolve | 多处函数从一个iview及image->layout[]取两面描述 | 逐aspect使用真实来源，分别处理store、load、clear、layer与resolve；同步改二级命令和动态local read |
| 驻留与同步 | 原生提交清单、BO寿命、heap别名及跨队列顺序必须覆盖两面 | 两个源BO及其元数据均列入提交；不修改现有源描述符，不搬家、不提前回收 |

`separateDepthStencilLayouts`允许同一图像两面采用不同布局；`maintenance7.separateDepthStencilAttachmentAccess`描述另一面读改写的访问规则。这两个能力均不解除06085的同view要求。锁定Turnip的maintenance7属性为false，源码说明D24S8读改写另一面的原因，不能把它直接推广成D32分离平面的硬件禁止。

## 3. 建议的原生分离附件模型

```mermaid
flowchart LR
    D[原深度图像与BO] --> DP[深度地址 行距 UBWC LRZ]
    S[原模板图像与BO] --> SP[模板地址 行距 tile]
    DP --> P[本次渲染的非拥有配对描述]
    SP --> P
    P --> R[Turnip原生DS绑定]
    D --> DS[原深度采样描述符]
    S --> SS[原模板采样描述符]
```

配对对象只组织视图和命令状态，不另建保存像素的组合image、不修改原纹理的物理存储。这样已用纹理和换搭档保持原资源身份；符合布局的heap纹理也能保留其offset与lease。

| 接口契约 | 要求 |
| --- | --- |
| 能力协商 | 区分标准Vulkan和版本化的原生DS能力；不伪报标准扩展，也不向普通vkCmdBeginRendering传入违反06085的两个view |
| 输入 | depth和stencil各有原view、mip、layer、实际格式、范围、布局和Load／Store／Clear；不把两个独立BO伪装成一个有单一内存绑定的VkImage |
| 图形管线 | 按真实depth／stencil组合生成兼容签名；采样资源ID和原view不变 |
| 命令寿命 | pair和两个源view的grants／BO在GPU完成前均保留；明确二级命令录制和重放所有权 |
| 依赖 | 两个原图独立计量访问。即使位于同一heap，也按物理重叠／子资源判断，避免只按heap hazard ID错误合并或漏掉模板 |
| 失败路径 | 非法组合返回具体原因；仅在已验证范围启用；复制回退有独立可测计数 |

直接采样仍需要feedback布局与正确屏障。锁定Turnip会因纹理feedback选择sysmem；零像素复制与更低帧时间分开验收，不通过全局强制sysmem或关闭LRZ／UBWC来交付性能候选。

## 4. 全局范围矩阵

| 场景 | 现状／可行性 | 结论级别 |
| --- | --- | --- |
| 新建同尺寸Private D32／S8、稳定配对 | C已用共同D32S8；主机逐像素及复制计数通过 | 已实现，C实机体感无明显变化 |
| 已独立使用的optimal D32／S8、频繁换搭档 | 独立平面地址提供原生直绑路线，可避免迁移像素 | 源码＋宿主字段探针；GPU原型待做 |
| 可渲染optimal布局的heap／导入 | 可沿用两个BO与offset；关键是别名、驻留及元数据 | 条件性设计，尚未验证 |
| mip／array／MSAA／resolve／memoryless | 地址结构有相应pitch／layer字段，但完整数据通路需要扩展 | 分阶段验证，现有C不覆盖全部组合 |
| D16＋S8、D24组合及其他格式 | 需要逐格式核对硬件模式和压缩，不沿用D32结论 | 未建立通用实现 |
| 任意线性／外部行距与格式 | 当前Turnip不开放线性D/S sysmem渲染；运行时也存在OverCause布局回退 | 需要布局限制、额外原生支持、采样侧仿真或物化 |
| 所有采样、外部共享与色彩格式转换 | 需独立研究描述符、着色器按需转换和CPU／跨进程观察语义 | 全局尚无统一零搬运实现 |

## 5. 已排查的捷径

| 方法 | 核对结果 |
| --- | --- |
| 直接把两个独立VkImageView传给标准动态渲染 | 违反06085；当前m2v也明确拒绝 |
| 只启用separateDepthStencilLayouts或maintenance7 | 不解除同view限制；布局／访问独立与独立图像绑定是不同能力 |
| 只删回退复制 | 已用纹理的数据不会自动进入组合存储，采样和提交顺序会失配 |
| 只改tu6_emit_zs两个BASE值 | 其余清除／加载存储／LRZ／描述符和BO寿命仍按旧来源处理，不构成完整实现 |
| 用普通DISJOINT多平面绑定拼D32＋S8 | Vulkan多平面plane接口与深度／模板aspect不同，不能套用YCbCr的plane0／plane1规则 |
| sparse／虚拟地址别名拼接 | 当前NativeAdreno后端has_sparse=false，绑定入口未实现；即使补齐，还受tile兼容、页粒度和mip tail限制 |
| 单纯降低深度精度／禁用模板／关闭效果 | 改变画面及渲染语义，不满足本项目目标 |

## 6. 后续实现门禁

| 阶段 | 交付与验收 |
| --- | --- |
| 原型1 | 版本化私有DS接口；两个已经写入不同数据的D32／S8源直接渲染；严格统计合并／回写为0；验证Load／Clear／Store、读写后采样及换搭档 |
| 原型2 | 恢复并验证UBWC／LRZ，GMEM和sysmem加载存储一致；BO驻留、提前释放、反序提交、跨队列event／fence、二级命令 |
| 扩展 | heap、别名、不同mip／尺寸／layer、MSAA／resolve逐项加矩阵，保留精确的未覆盖原因 |
| 实机 | Adreno732逐位D32／S8和颜色回读；固定场景C与原生分离路径交错对照，记录实际直接／回退次数、复制字节、P50／P95／P99和GPU时间 |

## 规范依据与证据

- [VkRenderingInfo：同imageView要求](https://docs.vulkan.org/refpages/latest/refpages/source/VkRenderingInfo.html)
- [Separate depth/stencil layouts](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_separate_depth_stencil_layouts.html)
- [Maintenance7：separateDepthStencilAttachmentAccess](https://docs.vulkan.org/features/latest/features/proposals/VK_KHR_maintenance7.html)
- [稀疏资源别名一致性](https://docs.vulkan.org/spec/latest/chapters/sparsemem.html)
- [VkImagePlaneMemoryRequirementsInfo：multi-planar aspect](https://docs.vulkan.org/refpages/latest/refpages/source/VkImagePlaneMemoryRequirementsInfo.html)
- [线性颜色附件扩展的范围](https://docs.vulkan.org/refpages/latest/refpages/source/VK_NV_linear_color_attachment.html)
- [研究证据与锁定输入](../../uke-artifacts/evidence/2026-11-30-global-zero-copy/README.md)
- [已部署共用存储C](GPU-GENSHIN-LOSSLESS-20261129.md#共用存储实现与普通渲染对照)


## 7. 原生分离DS v1实现

| 层 | 已实现 |
| --- | --- |
| Turnip | GetDeviceProcAddr显式返回私有query／begin；query拒绝超范围组合；begin创建命令池寿命的非拥有配对view，保留两个真实源，源资源及内存绑定不变 |
| 数据通路 | 深度／模板BASE、PITCH、stride各自取值；模板FDL、r2d／r3d清除、GMEM load／store、输入描述和generic clear选择真实模板平面；LRZ／UBWC跟随真实深度图 |
| m2v 0095 | 缺少任一版本化函数时保留标准路径；Pass针对原生pair枚举两个图像，独立屏障／manifest／退休；私有begin只在query通过后调用，实际次数有计数；pair暂不pass fusion |
| 桥接 | `m2v-ds-native=1`或值型标记NativeAdrenoMetal.ds-native启用；资格包明确关闭C共用分配以测试独立图；原神可选一次GPUprobe记录实际像素和private begin次数 |
| 验证 | 10类拒绝、3组独立源和命令清理契约通过；llvmpipe缺私有ABI时40项回归通过；正式Turnip／桥接／插件／kernel／payload、签名与D镜像 `647c8d717217`完整回读通过；D已按当次授权部署并重启，真实原生GPU自检与游戏结果待核对 |

[实现与资格证据](../../uke-artifacts/evidence/2026-11-30-native-split-ds/README.md)。当前v1限定D32＋S8独立optimal图像、单采样、2D同尺寸单mip／layer view且无resolve／高级flags；其余范围沿用已有回退。
