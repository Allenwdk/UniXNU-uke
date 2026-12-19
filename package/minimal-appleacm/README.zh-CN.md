# MinimalAppleACM

面向无 Apple SEP 安全隔区硬件的 UniXNU ARM64 平台的极简软件版 `AppleCredentialManager` IOKit 驱动。

通过启动参数 `acm=3` 启用（默认 `acm=0` 或未传时完全关闭、零 IORegistry 占用）。可与 [MinimalAppleSEP](https://github.com/TongHuaQWQ/MinimalAppleSEP) 配套实现端到端加密凭据校验（`LocalAuthentication` / `coreauthd` → `AppleKeyStore` → `MinimalAppleSEP`）。

> English documentation: [README.md](README.md)

---

## 1. 背景与动机

在非 Apple Silicon 的 ARM64 平台上通过 UniXNU 运行 macOS 时，苹果原厂 `AppleCredentialManager.kext` 因强依赖 `AppleSEPManager` 与 `IOSlaveProcessor` 而无法预链接进内核。缺失该驱动会导致 `coreauthd` 持续报错 `ACMContextCreateWithFlags rc=-5`，使依赖 `LocalAuthentication` 的图形化授权弹窗（如系统设置「允许任何来源」、「密码」App 解锁、Gatekeeper 放行等）无法完成。

`MinimalAppleACM` 以零硬件依赖、纯 C 状态机 + 延迟注册 IOKit 驱动的方式，实现了 `coreauthd`、`LocalAuthenticationCore` 与 `authd` 所需的最小命令集，并提供与 [MinimalAppleSEP](https://github.com/TongHuaQWQ/MinimalAppleSEP) 的内核态伴生桥接。

---

## 2. 当前已实现功能与 `MinimalAppleSEP` 关联

- **完整最小命令集（`acm=3`）**：
  - 上下文生命周期：`0x24`/`0x34`/`0x01`（创建）、`0x25`/`0x12`（跨进程 `CreateWithExternalForm`）、`0x13`（激活）、`0x02`（安全擦除释放）；
  - 每上下文 `8 × 256 B` 数据槽：`0x28`（`SetData`，`len=0` 安全擦除）、`0x29`（两阶段 `getSizeOnly` + `dataType`/`propertyId` 拆分 + `IOMemoryDescriptor`，仅为 `type ∈ {13, 14}` 动态生成 32 B `credentialEncodingSeed`）；
  - 环境变量表：`0x19`（含 `var=69` 26 B `ACMPoolInfo` 防 `coreauthd` 误杀上下文）、`0x2c`；
  - 凭据查询与移除：`0x04`（`ContainsCredentialTypeEx`）、`0x09`（`RemoveCredentialsByType`）。
- **macOS 27.3 `dataType=7` v2 加密传输解包**：
  - 纯整数实现 `HKDF-SHA256(salt=handle[16], ikm=seed_dt13[32], info="acm_transport")` + `AES-256-GCM`（16 B IV、空 AAD、16 B 认证标签），零 XNU 依赖、零 FP/NEON，经真机抓取向量与 1-bit 标签篡改单测验证。
- **与 [MinimalAppleSEP](https://github.com/TongHuaQWQ/MinimalAppleSEP) 的内核态深层直连**：
  - 导出 `minimal_acm_is_ready_kernel`、`minimal_acm_copy_passphrase_kernel`、`minimal_acm_attach_verified_passphrase_kernel`，供 `MinimalAppleSEP` 解包 `AppleKeyStore sel=42` 传入的 16 B ACM 句柄，并在真实验密通过后回写已验证状态（零编译期耦合，单用任一驱动均可正常运行）。
- **已验证凭据复用（`cmd=0x03`）与 300 秒单调 TTL 过期**：
  - 未经 `MinimalAppleSEP` 验证的上下文，以及任何生物识别独占（`TouchID`/`FaceID`/`DeviceOwnerAuthenticationWithBiometrics`）或 `Watch`/`Companion` 策略，均严格保持 Fail-Closed（`satisfied=0`）；
  - 仅在 `MinimalAppleSEP` 验证通过回写 `credTypesMask` 与单调时间戳 `verifiedAtSec` 后，`cmd=0x03` 对允许密码的策略返回 `satisfied=1, state=2`；
  - 超过 **300 秒（5 分钟）** 单调 TTL，或收到 `cmd=0x09`、`cmd=0x28 (dt=1|7)`、`cmd=0x02` 时，立即清零 `credTypesMask` 并擦除内存槽。

---

## 3. 安全边界与启动门控

- **非硬件 SEP**：上下文句柄、数据槽与传输种子仅保存在内核内存中，不声称硬件数据保护、SecureToken 或生物识别。
- **四档 boot-arg 门控（`acm=0|1|2|3`）**：`0`（默认零注册）、`1`（隔离节点 `"MinimalAppleACM"`）、`2`（仅审计 `"AppleCredentialManager"`）、`3`（启用最小命令集与 SEP 伴生桥接）。

---

## 4. 宿主单元测试

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 \
   -I. tests/minimal_acm_host_test.c MinimalAppleACMRegistry.c \
   -o /tmp/minimal_acm_host_test && /tmp/minimal_acm_host_test
```

预期输出：`minimal_acm_host_test: ALL PASSED (sizeof(MinimalACMCommandHeader)=8)`。

---

## 5. 真机实证摘要

在 Xiaomi Pad 7（`uke`, SM7675）/ UniXNU macOS 27.3（`26C5035r`，`acm=3 sep=3`）上实测通过：
- `LAContext` 跨进程往返与 `dataType=7` v2 AES-256-GCM 解包 100% 无损，`coreauthd` 零崩溃；
- 系统设置「允许任何来源」（`spctl --status => assessments disabled`）、「密码」App 解锁与系统设置改密全链路通关，配合 `MinimalAppleSEP` 实现错密码严格 `-536870194` 拒收、正确密码一次解锁与 300 s 单调 TTL 自动过期。
