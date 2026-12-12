# 2026-12-10 v1+SE 仍然冻结：VCN0Dec 死环复现

## 现象

- 本机 MacBookPro16,2（202.31.31.200 / Renoir DID 0x15e7），macOS 26.7.3 (25G342)
- 现役 kext：`nred/v1se-trace` 观测版，md5 `c91cad29`（= v1 + SE 拓扑补丁 + NRedTrace 埋点）
- 用户反馈：回退到 v1+SE 后再次整机卡死；卡死后 WindowServer 被看门狗收掉重启（`ps -o etime` 显示 WS 仅运行 1 分 56 秒，而系统 uptime 1:33）

## 证据（12-10 00:27:00 - 00:28:52，2 分钟内 5 份）

`/Library/Logs/DiagnosticReports/Kernel_2026-12-10-002700/002721/002740/002821/002852_*.gpuRestart`

最新一份 `002852` 关键字段：

```
Event:               GPU Reset
Application:         VTDecoderXPCServ
Signature:           2
Restart Channel:     12 VCN0Dec; last reset at 1:28:15.904952
CompletedTS = 0x30, SubmittedTS = 0x32
Sent to HW: TS = 0x31 (HW TS = 0x51, WPTR = 0x0) count = 2
FirstPendingCB: PID 40682, VTDecoderXPCServ, SubmitContext = Video, VMID = 5
Uptime 1:28:22.926027
```

- GFX / computeUQ0-7 / SDMA0 全部 `CompletedTS == SubmittedTS`，环干净
- 只有 VCN0Dec 有 2 个未回收 CB，`WPTR = 0x0` → 环指针归零、引擎不再消费
- 复位间隔 10-30 秒，形成风暴；累计 `gpuRestart` 60 份

## 结论

1. **SE 拓扑补丁与冻结无关**。SE 只修正 `gfx9_HwInfoInitData` 的 SE/CU 数（治 Metal compute 悬死、sips 卡死），不触碰 VCN 解码通道。回退到 v1+SE 冻结照旧，正是反证。
2. **冻结病灶仍是 VCN0Dec 死环**：OS 侧 `restart_channel` 复位只清 TS 计数器，不做 power-cycle，`WPTR` 停在 0x0，环永久卡死；下一次提交立刻超时 → 再次复位 → 风暴。
3. **v1+SE 的 `NRedVideoFix` 只是让 VCN 可被分配**（`NRedVCNEngineAllocated=1`），没有接管复位路径，也没有在 `stopQueue` 前 drain 队列。

## 参考项目中已验证的对症改动

| 仓库 | 提交 | 内容 |
| --- | --- | --- |
| vithalchowdary | `d0c9d74` | 复位时对 VCN2 做真正 power-cycle；lock-free 回收被跳过的 replay CB |
| vithalchowdary | `fb46002` | 硬化 power-cycle 顺序，冷却期 15s，超时后等待加护栏 |
| vithalchowdary | `b1668f2` | `stopQueue` 前 drain 队列；VCN2 硬件最小上电时长 |
| vithalchowdary | `6b97acc` | 上下文配额、keep-awake、自愈式复位冷却 |
| steve12311 | `6fa3312` / `151cba9` | 释放硬件前 drain VCN 队列；短暂保活 |
| xiaot-evo | `c7b5d0d` / `f810e12` | VCN2 硬解桥（Renoir 0x1638 验证）+ 共享页 VCN2 mask 固定 |

## 下一步（待执行）

1. 从 v1+SE 基线拉 `nred/v1se-vcnfix`
2. 源码级移植 `d0c9d74` + `fb46002` + `b1668f2`（不是二进制补丁，跟着 26.7.3 语义重写）
3. 249 编译 → 本机 EFI 部署 → 观察 `WPTR` 是否还归零、复位是否停止

## 相关

- `docs/freeze-2026-12-01-sticky-wedge.md`（粘滞死环原始分析）
- `docs/vt-metal-transfer-hang-2026-12-07.md` §13（VCN0Dec 风暴首次坐实）
