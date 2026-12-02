# OpenGL ES渲染器发现修复

适用：Xiaomi Pad 7／Adreno732／iPadOS27.0.1（24A446）。

| 项目 | 证据与状态 |
| --- | --- |
| 实机故障 | 微信8.0.80.34于18:54:29在`MB.AdBrandSer`调用abort；19:03:13复现stdout记录`context init failed, 0x0`和`root_ctx_ != nullptr`发布版断言 |
| 源码缺口 | `publishMetal`只发布Metal插件属性。24A446 `libGFXShared`同时找不到`IOGLESBundleName`和`IOGLESMetalBundleName`时跳过加速器 |
| 修复 | 两项bundle属性均指向系统`AppleMetalGLRenderer`，`IOGLESDefaultUseMetal`为布尔true；属性写入失败则停止服务发布 |
| 主机验证 | 生产属性函数ASan／UBSan通过；覆盖原缺失路径、用户Metal偏好两种覆盖、布尔类型、三次属性分配失败与服务发布顺序 |
| 系统资源 | 系统`default.metallib`经真实`Library::from_metallib`入口解析通过，共274函数 |
| 正式镜像 | 默认kernel／payload和完整FAT／内核分片回读通过；vendor_boot `2573e20bd41f`，GPU addon／trust保持上一版本 |
| 实机门禁 | 修复候选待部署；GLESIR私有编译、GPU绘制与像素读回待实机验证 |

```mermaid
flowchart LR
 A[EAGLContext API 3] --> B[系统GLEngine]
 B --> C[libGFXShared读取设备属性]
 C --> D[AppleMetalGLRenderer]
 D --> E[Adreno Metal设备]
 E --> F[Turnip和Adreno732]
```

## 消费端核对

| 24A446地址 | 行为 |
| --- | --- |
| `0x24b180be4` | 读取`IOGLESBundleName` |
| `0x24b180c04` | 读取`IOGLESMetalBundleName` |
| `0x24b180c18`／`0x24b180c88` | 两项为空则跳过设备 |
| `0x24b180c98` | 未设置用户UseMetal偏好时读取设备默认布尔值 |
| `0x24b180d3c`起 | 构造`/System/Library/Extensions/%s.bundle/%s`并加入插件 |
| `0x24b181050`起 | dlopen插件，解析GLD入口，创建设备 |

两项名称相同，用户覆盖偏好时也选择系统Metal渲染器。设备既有`MetalPluginName=NativeAdrenoMetal`保持原值。

## 验证入口

```sh
python3 scripts/check-uke-gles-discovery.py
python3 scripts/build-uke-gles-probe.py
```

第二条使用工作区默认iOS工具链和SDK生成4KiB签名的`build/gles-probe/uke-gles-probe`。独立程序依次检查ES3与ES2：根上下文、当前上下文、跨线程sharegroup、共享纹理、GLSL编译与链接、离屏FBO、三角形绘制和16×16精确RGBA回读。它不加入默认开机诊断。

主树默认构建入口为`./unixnu build kernel`与`./unixnu build payload`。逐版证据在工作区`uke-artifacts/evidence/2026-11-30-wechat-crash/`，镜像在`uke-artifacts/releases/2026-11-30-uke-gles-discovery/`。
