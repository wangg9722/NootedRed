# 11-30 本机卡死复盘：VCN0Dec 复位风暴（14.8.9 / Renoir）

结论：本次「UI 几乎无法使用 → 卡死 → 强制重启」与 `-NRedVCEOn` 实验版无关，也与 0.9.7 的显存补丁无关。
根因是 **VCN0Dec 硬件解码队列挂死**，同一根因自 11-26 起已经连续 5 天、共 20 次复位、5 次整机 panic 全部命中。

## 1. 现场（2026-11-30）

- 部署态：kext 0.9.7（UUID `D6C7D27D-…`，对应 master `52daccd`），
  boot-args 含 `-NRedDisplayFix -NRedVideoFix -NRedGLMetal -NRedVRAMAlloc -NRedAllocPagesUnderflow -NRedDebug`，**不含** `-NRedVCEOn`。
- ioreg：`NRedVCNCapabilityFlag=1`、`NRedVCNEngineAllocated=1`、`NRedVCNUserEnabled=1`、`NRedVCNNativeLoadReady=1`。
  即 14.8.9 上 VCN 硬解默认对外暴露，应用侧（VideoToolbox）会真的把解码帧投给 VCN0。
- 时间线（pmset + 日志）：
  - 08:58:49 用户唤醒，08:59:41 显示点亮；
  - 09:08:23 三次 `psp_np_fw_update_vcn_sram load fw`（正常会话初始化，无异常）；
  - 09:53:13–17 五个宿主进程先后 request `com.apple.coremedia.videodecoder`；
  - 09:54:01.375 由 WeChatAppEx Helper(GPU)[1541] 拉起 `VTDecoderXPCService[16771]`；
    09:54:01.559 PSP 重载 VCN 固件；
  - 09:54:02.5 `waitForStamp` 首次 1s 超时（stamp 31，gpu_stamp=29）；
  - 09:54:07.33 `channel 12 VCN0Dec event timeout; pending stamps [30..34]`；
    09:54:07.93 `VCN0Dec is hung! (lastReadTimestamp=0x1d)`；
    09:54:08.33 `HangFlags … FenceNotRetired 1, PerEngineReset 0, FullAsicReset 1` → 整芯片复位；
  - 09:54:18 / 09:54:29 / 09:58:29 又三次同通道复位（复位后恢复不彻底，再次挂）；
  - 09:59:13、09:59:50 WindowServer 两次 `userspace_watchdog_timeout.spin`（线程样本停在 Metal/CA 调用里）；
  - 约 09:59→10:01 UI 完全不可用，10:01:57 重启，10:02:05 生成 panic。

panic 原文：`userspace watchdog timeout: no successful checkins from WindowServer (2 induced crashes) in 120 seconds`。

## 2. 为什么是 VCN0Dec，而不是显存或 VCE

- 复位报告：`Restart Channel: 12 VCN0Dec`，`FirstPendingCB: PID=16771 VTDecoderXPCService, SubmitContext=Video, VMID=11`。
- 通道状态：`CompletedTS=0xd1 / SubmittedTS=0xd6`，硬件读指针停在 `0x1d`，即**引擎接单后一格都没执行**，是固件/引擎卡死，不是 fence 写回丢失。
- 挂死发生在「新解码会话初始化 + PSP 重载 VCN SRAM 固件」之后的第一笔提交；同一时段日志里 `Failed to allocate size` 计数为 0，显存链路没有参与。
- 09:08 同一套固件重载做了三次且正常解码，说明「重载」本身不是必然触发，触发条件是这次初始化/上线时序或该会话的 IB 内容。

## 3. 五天来的统计（同一根因）

| 日期 | gpuRestart | panic | 通道 |
|---|---|---|---|
| 11-26 | 4 | 2 | 全部 `12 VCN0Dec` |
| 11-27 | 6 | 1 | 全部 `12 VCN0Dec` |
| 11-28 | 2 | 0 | 全部 `12 VCN0Dec` |
| 11-29 | 5 | 1 | 全部 `12 VCN0Dec` |
| 11-30 | 3 | 1 | 全部 `12 VCN0Dec` |

20/20 复位都是 VCN0Dec；5/5 panic 都是 WindowServer watchdog。11-21~11-25（VCN 未对外暴露时期）为 0。
这解释了「为什么以前能连续开机一周，现在几天就卡」：差别不在显存回收，而在 VCN 解码对外暴露。

## 4. 代码侧发现（关键）

- `NootedRed/X5000.cpp` 的 `vcnExposedOnThisOS()`：`currentKernelVersion() < MACOS_26 → return true`。
  即 14.x 无条件暴露 VCN，没有与 26.x 对应的门控。
- `NootedRed/VCN.cpp` 的功能性补丁（`waitForIdle`、`submitCommandBuffer→signalGPUWorkSubmitted`、`timestampUpdated`、`init` 等，
  `VCNKernelProfiles::patches` / `VCNLegacyKernelData::Patches*`）全部以 `AMDRadeonX6000_*` 符号为作用对象，
  而 14.8.9 的 Renoir 走的是 `AMDRadeonX5000_*`（日志 `AMDRadeonX5000HWLibs`、复位报告 `AMDRadeonX5000_AMDVega10GraphicsAccelerator`）。
  → 14.x 路径上没有等价补丁，ioreg 里 `NRedVCNIdleGfxOffFix=1` 只是「X6000 kext 那套补丁装成功了」，对本机实际路径无效。
- 现有唯一可零改动回退的开关：`-NRedNoVCNEngine`（`VCN.cpp:262`，已在 0.9.7 内），
  只关本地引擎分配、保留用户态补丁，效果是 VideoToolbox 不再看到 VCN 解码器，回落到软解。

## 5. 修复方向（按可持久性排序）

1. **把复位收敛到 VCN 单引擎**（推荐，真正的可持续方案）
   现在 `HangFlags: PerEngineReset 0 / FullAsicReset 1`，解码会话卡死连带整芯片复位，
   于是 DCN 音频管线（AZ/AFMT/DP_SEC）被打断、GFX 队列清空、WindowServer 等 GPU 永不返回 → watchdog panic。
   如果能把 AMD 的挂死策略改成 per-engine（VCN0 单独 reset，与 Linux amdgpu 的 UVD ring reset 同构），
   最坏结果只是该解码会话失败、应用回退软解，UI 与音频不再受牵连。这是把「偶发未解的固件问题」隔离掉，而不是等它不再发生。
2. **补齐 14.x 的 VCN 初始化/提交校验**
   在 X5000 路径上增加「引擎真的可执行」判据后再放行提交（读 UVD/VCN status idle 位、PSP 固件加载状态），
   失败则让该会话回退软解。需要先在本机用 `NRedDebug` 采集 VCN 寄存器，把 `psp_np_fw_update_vcn_sram` 之后的状态码取证出来。
3. **无条件门控**（保底）
   把 `vcnExposedOnThisOS()` 改成 14.x 也受 `-NRedVCNOff`/`-NRedNoVCNEngine` 控制，
   并在 14.x 默认关、26.x 默认开（与现有 0.9.7 策略相反），避免 14.8.9 继续踩同一颗雷。

## 6. 当前状态与已知代价

- 若加 `-NRedNoVCNEngine`：不再有 VCN0Dec 提交 → 不再有该根因的复位；代价是本机所有视频解码走 CPU（Renoir 无 Intel QSV，1080p 软解约占 15–30% CPU）。
- 249（26.7.3）同样是 VCN 默认暴露；若第 1/2 项未落地，它也会踩到同类挂死，只是 26 上有 X6000 那套补丁、概率更低。
- 本次没有证据指向显存 v2 分支或 `-NRedVCEOn` 实验；VCE 那条线已判负，不复用。

## 7. 已落地的取证手段（本轮）

`tools/nred-forensics/`：root LaunchDaemon，监听 `/Library/Logs/DiagnosticReports` 新出现的
`*.spin` / `*.gpuRestart` / `*.panic`，在重启前的 1~2 分钟窗口里抓
WindowServer 与每个 `VTDecoderXPCService` 的调用栈、完整 ioreg（含全部 `NRed*` 属性）、
进程表、触发前 8 分钟内核日志与 VCN 日志，落到 `/var/log/nred-forensics/<ts>/`（保留 10 份）。

这样下次挂死拿到的是「活体现场」而不是只有 GPU 死后转储，才能判断：
解码提交是否根本没有进入引擎、WindowServer 是阻塞在 Metal 等待还是被别的锁拖住、
以及复位前 VCN 会话的进程/属性组合。
