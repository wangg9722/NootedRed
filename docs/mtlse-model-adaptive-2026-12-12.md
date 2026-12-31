# MTLSE 按型号适配（2026-12-12）

## 背景

原 `UserMtlShaderEngine` 是“按型号决定打不打”，但不是“按型号决定打成什么”：

- 白名单通过后统一 `4 -> 1`
- `kReplace` 固定 `$1`
- 页面指纹只对应 26.7.3 / Renoir 这一页
- `pageDone` 让补丁只打一次，页被回收后不会重打
- `NRedMTLHwInfoApplied` 是打补丁时的锁存值，不能证明当前页仍是目标值

## 改动

1. 增加 `kTopologies`，以 `deviceID` 为键给出 `shaderEngines` / `expectedSites` / 型号名。
2. 替换值改为 `topology->shaderEngines`，不再固定 `1`；目标本来就是 4 时自然跳过。
3. 页面指纹把 SE immediate 的 4 字节设为 wildcard，因此同一指纹同时匹配原版 `04` 和已打过的 `01/02`。
4. 去掉 `pageDone` 早退；每次 `_cs_validate_page` / `_cs_validate_range` 都重新校验，缺哪处补哪处。
5. 站点数必须等于 `expectedSites` 才写入；不匹配时拒绝修改并报 `state=4`。
6. 新增观测属性：`NRedMTLSE_supported`、`NRedMTLSE_unsupported`、`NRedMTLSE_targetSE`、`NRedMTLSE_expectedSites`、`NRedMTLSE_sites`、`NRedMTLSE_patchedNow`、`NRedMTLSE_pageHits`、`NRedMTLSE_repatch`、`NRedMTLSE_state`。

## 型号表

| deviceID | 型号 | 目标 SE | 期望站点 |
| --- | --- | --- | --- |
| 0x15D8 | Picasso | 1 | 3 |
| 0x15DD | Raven | 1 | 3 |
| 0x164C | Renoir | 1 | 3 |
| 0x1636 | Renoir | 1 | 3 |
| 0x15E7 | Green Sardine | 1 | 3 |
| 0x1638 | Renoir / Green Sardine | 1 | 3 |

当前 NRed 支持的 APU 在 `X5000::wrapSetupAndInitializeHWCapabilities` 中都是 `seCount = 1`；表里逐型号列出，后续出现 2 SE 的型号时只改表，不改补丁逻辑。

## 验证

- 249 独立副本 `/Users/hl-king/nred-mtlse-model-build`，分支 `nred/mtlse-model`
- `xcodebuild -configuration Release`：`BUILD SUCCEEDED`
- 新 kext md5：`27709b78e5821b84de2848760597fc20`，`CFBundleVersion = 0.9.8`
- 在 249 的 `dyld_shared_cache_x86_64h.03` 页 `0x10C56000` 离线验证：
  - 指纹命中页内 `0x111`
  - 站点 `0x121 / 0x16C / 0x1A9`，共 3 处
  - 目标 SE=1 和 SE=2 都能写入，且写入后指纹仍命中、二次执行幂等
- 当前磁盘页已经是 `1`（此前补丁已落盘），所以本机运行会走 `state=2`（already patched）；只有页回到 `04` 时才走重打路径。

## 限制

- 指纹目前只覆盖 26.x / 26.7.3 的 `_gfx9_HwInfoInitData` 页；其他 Darwin 版本没有条目，遇到未知页会 skip 并报 `state=3/4`，不盲打。
- 未部署到 EFI、未重启 249、未做 VT 复现验收；本机未做任何写入。
