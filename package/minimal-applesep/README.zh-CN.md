# MinimalAppleSEP（`0.2.0-hardened` 中文说明）

面向无 Apple SEP 硬件的 UniXNU ARM64 平台的实验性、可选（opt-in）SEP / KeyStore 伴生密钥库驱动。对接 UniXNU 既有 `AppleKeyStore`（`aks=1`，`NativeKeyStoreEvents.cpp`），并与 [MinimalAppleACM](https://github.com/TongHuaQWQ/MinimalAppleACM) 配套实现端到端加密本地认证。

> English documentation: [README.md](README.md)

---

## 1. 架构定位与 `MinimalAppleACM` 的关联

- **组件家族**：`MinimalAppleSEP`（与 `MinimalAppleACM`、`MinimalAppleSMC` 统一命名体系）。
- **不与既有 `AppleKeyStore` 冲突**：`MobileKeyBag` / `LocalAuthentication` / `coreauthd` 仍只与 UniXNU 原生 `AppleKeyStore` 通信；本组件不注册重复的 `AppleKeyStore` 类，而是通过内核 C 桥接（`minimal_sep_verify_aks_password_kernel`、`minimal_sep_query_keybag_state_kernel`、`minimal_sep_aks_audit_kernel`）接入现有 AKS。
- **与 [MinimalAppleACM](https://github.com/TongHuaQWQ/MinimalAppleACM) 的深层直连（支持自动降级）**：
  - 两个驱动零编译期耦合，可独立部署；同时启用 `acm=3 sep=3` 时由 `KeyStoreProbe` 在运行期注册 `MinimalSepAcmBridgeOps`（`MinimalSEPAcmLink = "linked"`）：
    1. `AppleKeyStore sel=42 (kAKSVerifyPassword)` 将 16 B ACM 句柄（`UKEACM\x01\x00` 魔数，支持 `s0`/`s1` 双句柄回退）交由 `MinimalAppleSEP`；
    2. `MinimalAppleSEP` 严格在 `fLock` 之外调用 `MinimalAppleACM`（无环锁序 `AKS → ACM → SEP`）解包 `dataType=7`（`AES-256-GCM`）密文；
    3. `MinimalAppleSEP` 在锁外执行 `PBKDF2-HMAC-SHA512` 校验并更新锁定状态，通过后回写 `MinimalAppleACM` 激活 300 秒已验证凭据复用（`cmd=0x03`）。
  - 未启用 `MinimalAppleACM` 或设置 `sep-acm=0` 时自动降级为 `standalone`/`degraded`，绝不崩溃。

---

## 2. 当前已实现功能

- **四档启动门控（`sep=0|1|2|3`）**：`0`（默认零注册）、`1`（隔离节点）、`2`（仅审计，写入/校验 Fail-Closed）、`3`（启用本地 keybag、AKS 桥接与 ACM 直连）。
- **零硬编码、零明文落盘的 `PBKDF2-HMAC-SHA512` 校验器**：
  - 纯整数实现 SHA-512 / HMAC-SHA512 / PBKDF2-HMAC-SHA512（零 XNU 依赖、零 FP/NEON）；
  - root-only `sel=7 (kMinimalSepSelSetPbkdf2Verifier)` 接收 OpenDirectory 的 `SALTED-SHA512-PBKDF2` 盐值、迭代次数与哈希，支持用户改密后热更新；
  - 锁拆分校验（PBKDF2 计算严格在 `fLock` 外执行，~39.5 ms 不阻塞其他调用）。
- **`AppleKeyStore` 失败计数与退避实时透传（`sel=17/35/142`）**：
  - `VerifySecret` 与 `SetSecret` 轮换同步执行 5 次失败 / 60 秒单调锁定；任意失败立即清 `unlocked=0`；
  - `minimal_sep_query_keybag_state_kernel()` 将真实 `"sfa"`（失败次数）与 `"sb"`（退避秒数）透传给 `aks_get_device_state` / `aks_get_extended_device_state` / `aks_internal_state`。
- **三档诚实根密钥后端（`MinimalAppleSEPBackend.h`）**：
  1. **`qtee-rpmb`（`backend=3`，`caps=0x3c`）**：已在 `uke/MinimalAppleSEPUkeBridge.cpp`（`-DMINIMAL_SEP_HAVE_QTEE_BRIDGE=1`）为 SM7675 `uke` 实装。启动时执行 **100% 只读、零写入**的四重硬件证明：`/chosen/unique-chip-id` + QTEE SMC SHM 检查（`sm7675_scm_call(0x0c, 0x1c)`）+ UFS Device/Geometry/RPMB Unit/Serial 描述符（`native_ufs_query_desc`）+ JEDEC UFS RPMB `READ_WRITE_COUNTER (0x0002)`（Well-Known LUN `0xC4`，校验 `rspType=0x0200`/`rspRes=0x0000`/nonce/偏移 `196..227` 非零硬件 HMAC，**绝不写入原厂 RPMB 扇区**），在 IORegistry 发布 `MinimalSEPQteeDiag`；任一环节失败自动 Fail-Closed 回退 `backend=2`；
  2. **`platform-identity`（`backend=2`，`caps=0x32`）**：强绑定 `/chosen/unique-chip-id` 的不可变平台身份 KDF；
  3. **`software-ephemeral`（`backend=1`，`caps=0x31`）**：内核 CSPRNG 软件根密钥（宿主单测与早期 bring-up，绝不虚标硬件能力）。
- **v2 密文封装（`MSE2`）**：60 字节头（`"MSE2"` + `handle` + `plainLen` + 16 B 随机 nonce + 32 B HMAC-SHA256）。

---

## 3. 真机实证摘要（Xiaomi Pad 7 `uke`, macOS 27.3 `26C5035r`）

- `MinimalSEPBackend = "qtee-rpmb"`（`backend=3`，`caps=0x3c`），`MinimalSEPQteeDiag = "ok dev=64B unit=35B serial=26B rel_wr=64 rpmb_wc=12145"`；
- `MinimalSEPAcmLink = "linked"`，「密码」App 错密码严格 `-536870194` 拒收、正确密码一次解锁；
- `aks_get_extended_device_state(0)` 输错密码实时返回 `failed=1`、正确密码归零 `failed=0`；
- 系统设置改密后由 OpenDirectory 同步守护 45 ms 内热更新 `keybag 3`，旧密码立即拒收、新密码一次通过；
- **能力边界**：FairPlay（`hi32` / `cryptid=1`）、Apple BAA 硬件证书、iCloud ADP 因强依赖苹果出厂熔丝私钥与证书链，明确不在本驱动范围内。

---

## 4. 宿主单元测试

```sh
cc -Wall -Wextra -Werror -O2 \
   -I. MinimalAppleSEPRegistry.c tests/minimal_sep_host_test.c \
   -o /tmp/minimal_sep_test && /tmp/minimal_sep_test
```

9/9 宿主回归测试全部通过。
