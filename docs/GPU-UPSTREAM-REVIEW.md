# GPU 原神提交整理与上游计划

全部四组已按用户授权发布，三仓共12个Draft并已互链。现用AdrenoMetal `8a9e3dc`、D `647c8d717217`与默认构建输入保持不变。

| 组 | 范围 | AdrenoMetal | UniXNU | LLM-Docs |
| --- | --- | --- | --- | --- |
| 1 | 正确性修复 | [#80](https://github.com/UniXNU/AdrenoMetal/pull/80) | [#335](https://github.com/UniXNU/UniXNU/pull/335) | [#3](https://github.com/UniXNU/LLM-Docs/pull/3) |
| 2 | 复制优化 | [#81](https://github.com/UniXNU/AdrenoMetal/pull/81) | [#336](https://github.com/UniXNU/UniXNU/pull/336) | [#4](https://github.com/UniXNU/LLM-Docs/pull/4) |
| 3 | opt-in共用存储 | [#82](https://github.com/UniXNU/AdrenoMetal/pull/82) | [#337](https://github.com/UniXNU/UniXNU/pull/337) | [#5](https://github.com/UniXNU/LLM-Docs/pull/5) |
| 4 | 原生分离DS实验 | [#83](https://github.com/UniXNU/AdrenoMetal/pull/83) | [#338](https://github.com/UniXNU/UniXNU/pull/338) | [#6](https://github.com/UniXNU/LLM-Docs/pull/6) |


后组目标为上游main，总diff包含前组尚未合并内容；正文提供本组增量compare与依赖链接。合并顺序1→2→3→4，每组合并后重定位后组并对齐core gitlink。原生分离接口保持实验Draft，未宣称全场景0额外复制或原生GPU资格通过。

## 已验证本地审查快照

Docs公开分支增加了真实PR链接提交，实际远端head以[发布核对](../../uke-artifacts/reviews/2026-11-30-gpu-upstream/published/all-publication.json)为准；下表保留原本地审查输入。

| 组 | 分支 | AdrenoMetal | UniXNU | LLM-Docs |
| --- | --- | --- | --- | --- |
| 1 | `pr/genshin-render-correctness` | `e8a8691` | `99fbf92` | `fbc803f` |
| 2 | `pr/genshin-ds-transfer-reduction` | `378d113` | `41c611c` | `2a7691b` |
| 3 | `pr/genshin-shared-ds-storage` | `3075b87` | `ccbf929` | `942340b` |
| 4 | `pr/native-split-ds-prototype` | `324f6e1` | `0f8cf85` | `056f527` |

| 组 | 范围／验证 | 处理 |
| --- | --- | --- |
| 1 | FIFO预留、压缩采样资产、分离附件及aspect快照；干净上游31项、16轮C接口、runtime128轮预留清理／后继推进通过 | 3个Metal＋2个core＋1个Docs提交，三仓Draft已建立并互链，待补Apple目标CI |
| 2 | 复制裁剪、连续pass保留、opt-in feedback；32项通过 | 三仓Draft已发布，前组合并后重新定位main审查 |
| 3 | 首次共同存储、描述符grants与创建校验；34项通过 | 三仓Draft已发布，上游草稿改为opt-in，C体感收益未明显 |
| 4 | 原生分离DS私有接口与显式资格probe；35项fallback通过，Mesa补丁对上游序列三方应用干净 | 三仓实验Draft已发布；原生GPU逐位结果／实际调用率、上游组合构建及完整LRZ／GMEM／BO门禁待补 |

基线分别为AdrenoMetal `a4f768f`、UniXNU `47657585`、LLM-Docs `f9ea9f5`。未携带iPadOS缓存、旧metallib、参数编码、视频与板级改动；现有[AdrenoMetal #79](https://github.com/UniXNU/AdrenoMetal/pull/79)、[#76](https://github.com/UniXNU/AdrenoMetal/pull/76)、[#73](https://github.com/UniXNU/AdrenoMetal/pull/73)及[m2v #1](https://github.com/UniXNU/metal2vulkan/pull/1)独立推进。

先发布Metal依赖分支，再发布引用它的core分支，同时建立LLM-Docs PR并回填真实互链。后组本地基于前组，前组若squash合并须按旧阶段边界重定位并核对gitlink；上游目标仓main必须实际存在，不能直接把fork私有分支当上游base。

[完整审查包](../../uke-artifacts/reviews/2026-11-30-gpu-upstream/README.md)含12份PR正文、逐组mbox、3个Git bundle及验证日志；四组发布记录保存在包内published/；Docs公开分支已回填全部真实PR链接，原本地审查refs保留。Apple目标CI尚未执行，后组待前组合并后重定位。
