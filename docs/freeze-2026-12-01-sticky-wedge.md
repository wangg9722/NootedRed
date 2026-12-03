# 2026-12-01 15:25 卡死复盘：VCN0Dec 复位后印章错位导致的复位风暴

本次是取证守护升级（实时落盘内核日志）后第一次完整抓到现场，也是第一次抓到
**首次挂死之前**的上下文。结论比前几次更进一层：挂死的触发仍然是极小概率事件，
但**真正杀死系统的不是那一次挂死，而是复位之后永不收敛的复位风暴**。

## 1. 现场概要

| 项 | 值 |
| --- | --- |
| 机器 | MacBookPro16,2 / macOS 14.8.9 (23J631) / x86_64 |
| 驱动 | NootedRed 0.9.7（master 52daccd），Renoir，`NRedVCNDeviceID=0x15E7` |
| 开机 | 约 11:00（wall），崩溃时 awake 3h21m |
| 首次挂死 | 2026-12-01 15:25:52.225 |
| 最后一次复位 | 2026-12-01 15:27:39.328 |
| 挂死/复位次数 | **17 次，约 6.6 秒一次，连续 107 秒** |
| 结局 | 15:33:50 WindowServer 被 userspace watchdog 杀掉并由 launchd 重启；**系统未 panic** |
| 现场留存 | `/var/log/nred-forensics/20261201-sticky-wedge/`（内核日志快照 + 15:27:16 spin） |

## 2. 触发源：QuickLook 视频缩略图

`com.apple.quicklook.ThumbnailsAgent[902]` 在 15:25:42–15:25:43 连续入队缩略图请求
（`Thumbnail Request Enqueued` → `Thumbnail Generation`），其下游即
`VTDecoderXPCService`（TCC 记录：requestor = WindowServer[162]，accessor =
`com.apple.coremedia.videodecoder`）。约 15:25:46 提交第一笔解码。

首次超时的等待时间就是证据：`wait time 5536ms`，即这笔提交从 15:25:46.7 起就再没被 retire。

**重要**：本次全程**没有任何 PSP 固件重载**（日志中 `psp_np_fw_update*` 零命中）。
11-30 09:54 那次是"重载后立刻挂"，容易误以为重载是触发条件；本次证明
**固件重载既不是必要条件，也不是充分条件**——稳态解码跑了 4.5 小时后自行挂死。

## 3. 真正的机制：复位后印章错位，且不可自愈

首次挂死那一刻：

```
15:25:52.225 waitForStamp: timeout waiting for stamp 11 (gpu_stamp=9)
15:25:52.761 Timestamp 0xb on channel 12 VCN0Dec is not expired; stamp: 0x9 -> 0x9;
             HW stamps: read 0x9 -> 0x9, sent 0xb; wait time 5536ms
15:25:52.761 channel 12 VCN0Dec event timeout; pending stamps [10..11]
15:25:53.362 channel 12 VCN0Dec is hung! (lastReadTimestamp=0x00000009)
             HangFlags: FenceNotRetired 1, PerEngineReset 0, FullAsicReset 1
```

此后的 16 次，形态完全相同，且有两个恒定特征：

1. **`lastReadTimestamp` 恒等于 `0x9`（17/17 次）**，无论复位多少次都不变。
2. **硬件侧 read 指针每次复位后前进 2，永远落后 sent 2 格**：
   `0x1b/0x1d → 0x1d/0x1f → 0x1f/0x21 → 0x21/0x23 → … → 0x29/0x2b`

也就是说：**硬件其实一直在正常 retire 新提交**（read 跟着 sent 涨），
但驱动仍在等 **stamp 0xb**——一个在复位前提交、复位后再也不会被 signal 的旧印章。
`pending stamps [10..11]` 这条队列**在 FullAsicReset 之后从未被清理**。

于是形成一个死循环：

```
等 0xb（等不到）→ 1010ms 超时 → event timeout → is hung → FullAsicReset
   → 硬件复位、印章基线换到新空间（0x1b…）→ 旧 pending [10..11] 依然留在队列
   → 下一次提交 → 继续等 0xb → 再超时 → 再 FullAsicReset → …
```

这就是"复位风暴"。它跟触发概率完全解耦：**哪怕只触发一次，只要没人销毁这个解码会话，
复位就会每 7 秒来一次，直到把系统拖死**。

反过来说，本次风暴停止的时机也印证了这一点：最后一次复位 15:27:39 之后不再复发，
对应缩略图请求超时、**解码会话被销毁**（pending 队列随会话一起清掉）。
**循环的唯一天然出口是解码会话消失**，而不是复位成功。

## 4. 为什么整机 UI 死掉：WindowServer 主线程就卡在这条链上

15:27:16 的 `userspace_watchdog_timeout.spin`（Duration 5.56s，12 steps）：

- `Thread 0x361 "ws_main_thread"` **12/12 个样本**都在同一条栈上，
  进程总 CPU 时间仅 1.604s → 完全是阻塞态，不是忙等。
- 栈：`SkyLight → QuartzCore → Metal → AMDRadeonX5000MTLDriver(+1394198) → Metal → wait…`

即 WindowServer 主线程在 **Metal 驱动里等一个永远不会完成的 GPU 命令缓冲**。
因为缩略图解码就是 WindowServer（经 QuickLook）发起的，VCN 一挂，
合成器主线程跟着停摆 → 120 秒无 checkin → watchdog 杀 WindowServer。
**这就是"整个界面卡死"的直接机理，不是显卡整体坏了。**

## 5. 为什么这次没有 gpuRestart 报告（取证教训）

15:27:16 的 spin 里明确写着：

```
Launchd throttled processes:
  system/com.apple.DumpGPURestart throttled after exit():
  not throttled sample 1, throttled samples 2-12
```

launchd 对 `com.apple.DumpGPURestart` 做了节流，所以**复位风暴期间只有第一次可能出报告，
后续 16 次全被吞掉**。今天 `*.gpuRestart` 一个都没有，不是没发生复位，而是报告被节流。
今后判断"有没有复位"必须以内核实时日志为准，不能只看 DiagnosticReports。

## 6. 修复方向

按"从根上收敛爆炸半径"排序，而不是继续做暴露门控：

**A. 复位后清理旧印章（治本）**
在检测到 VCN0Dec 挂死并执行复位后，把该 channel 的 pending stamp 队列按新基线重建，
而不是保留复位前的 [10..11]。这需要 hook `AMDRadeonX5000` 的 channel 复位完成路径。
阻塞点：`AMDRadeonX5000` 二进制在加密 `BootKernelExtensions.kc` 内，离线取不到符号，
只能在运行期用 KernelPatcher 逐个试解析——需要一次重启换一张候选符号表。

**B. 会话级隔离（可立即做，且不是门控）**
风暴的唯一出口是"解码会话消失"。因此可以做一个内核侧或用户侧的守卫：
同一 VCN channel 连续 2 次 `event timeout` 时，**主动销毁该解码会话/杀掉对应
VTDecoderXPCService**，而不是做第 3 次 FullAsicReset。
代价：一次缩略图/一次视频解码失败，回退软解；收益：整芯片复位风暴变成一次局部失败。
这与"默认关掉 VCN"性质完全不同——VCN 仍然正常对外可用。

**C. 把 FullAsicReset 降级为 per-engine reset（收敛半径）**
`HangFlags` 里 `PerEngineReset 0 / FullAsicReset 1` 说明驱动主动选择了全芯片复位。
若能改成只复 VCN 引擎，WindowServer 的 GFX 队列就不会被牵连。

**当前判断**：B 是唯一能立刻兑现、且不牺牲硬解的方案；A 是真正的治本；
C 依赖与 A 相同的运行期符号探测能力。三者都不改变 VCN 的暴露策略。

## 7. 与历史结论的关系

- 11-27 文档（`vcn0dec-stall-2026-11-27.md`）：确认挂死通道恒为 VCN0Dec、损伤放大器是 FullAsicReset。
- 11-30 文档（`freeze-2026-11-30-vcn0dec-recurrence.md`）：确认 VCN 在 14.x 无条件暴露、
  功能性补丁全打在 X6000 符号上（对本机 X5000 路径无效）。
- 本文：补齐缺的一环——**复位之后为什么不收敛**。并把"固件重载是触发条件"这一假设证伪。

---

## 十二、2026-12-03 补记：一次被误读的“守卫零触发”

12-03 15:41 再次发生同形态复位风暴（14 次 `is hung`、两份 WindowServer watchdog spin、15:44 强制重启）。

事后复盘发现一个关键事实：**那次卡死的开机根本没有加载带守卫的 kext。**

卡死现场 `/var/log/nred-forensics/20261203-154253/kextstat.txt` 记录为：

```
org.ChefKiss.NootedRed (0.9.7) D6C7D27D-D555-3A69-9AD0-854030D8E869
```

版本对照：

| 构建 | UUID | 部署位置 |
|---|---|---|
| pre-stormguard（11-29 音频 A/B 版） | `D6C7D27D-D555-3A69-9AD0-854030D8E869` | 卡死那次开机实际加载 |
| v1（X6000 `waitForHwStamp` 守卫） | `E04DED19-C560-3D37-AA71-68A6BE2AD25A` | 12-02 写入 ESP，12-03 15:44 重启才首次加载 |
| v2（事件机层守卫 + 符号探测） | `39595825-A310-32F3-B1C0-AD494ADE255C` | 12-03 16:05 写入 ESP，待下次重启 |

时间线：12-02 凌晨开机（载入 D6C7D27D）→ 12-02 白天把 v1 写进 ESP 但未重启 → 12-03 15:41 卡死 → 15:44 重启（首次载入 v1）。

因此“风暴期间没有 `storm guard` 日志、ioreg 也没有 `NRedVCNStormGuard`，故 X6000 钩点无效”这一推论**前提不成立**：守卫从未进入内存，零触发是必然结果，不具备证伪力。

### 仍然成立的判据

内核日志中真实超时信息由两条来源打印，与 X6000 无关：

```
IOAcceleratorFamily2 :: IOAccelEventMachine2::waitForStamp(int32_t, stamp_t, stamp_t *)
AMDRadeonX5000 ... Timestamp 0x51d5 on channel 12 VCN0Dec is not expired; stamp 0x51d3 -> 0x51d3;
                    HW stamps: read 0x51d3, sent 0x51d8; wait time 6004ms, ret 0xe00002e9
```

⇒ 14.8.9 上 VCN 通道的等待/超时判定发生在 X5000 侧与事件机层，X6000 的 `AMDHWChannel::waitForHwStamp` 大概率不在调用链上。这是“很可能”，不是“已证伪”。

### 本轮处置

v2 不删除 X6000 钩子，而是在 `com.apple.iokit.IOAcceleratorFamily2` 的 `IOAccelEventMachine2::waitForStamp` 上再加一层，两钩并存、任一生效即可收敛。判据改为按 (通道, 印章) 组合自适应：同一组合连续两次超时即旁路等待、不再 `signalHardwareError`，不写死通道号。同时探测 X5000 信道符号（`NRedVCNProbeMask`），为下一轮精确挂钩做准备。

### 教训

1. 判断“补丁无效”之前，必须先确认**该 boot 实际加载的是哪个构建**（`kextstat` UUID），不能凭“已部署到 ESP”推断“已加载”。
2. ESP 写入不等于生效；未重启期间的所有现场都属于旧版本，不能用于评价新代码。
3. 现场固化脚本必须保留 `kextstat.txt`（本次正是靠它纠正了结论）。

---

## 十三、2026-12-03 21:00 补记：v2 实测结果——新钩子根本没装上

v2 上线后登录阶段即卡死（20:51 开机，20:53:41 首次超时，20:57:20 watchdog panic）。取证结论：

| 项 | 实测值 | 含义 |
|---|---|---|
| `NRedVCNEventStampHooked` | **0** | 猜测的 `IOAccelEventMachine2::waitForStamp` 符号解析失败，钩子未安装 |
| `NRedVCNProbeMask` | **15** | X5000 `AMDHWChannel` 的 `waitForHwStamp`/`waitForIdle`/`timestampUpdated`/`reset` 四个符号全部存在 |
| `storm guard` 日志 | 0 次 | X6000 钩子仍未触发 |
| gpuRestart | `Restart Channel: 12 VCN0Dec`，CompletedTS=0x7 / SubmittedTS=0x9 | 同一通道、同一形态；首个 pending CB 来自 `VTDecoderXPCService`(PID 1847) |

⇒ v2 的实际行为等价于 v1（只多了无效的探测），登录卡死不是 v2 引入的新故障，而是 VCN0Dec 老问题在登录阶段复现。风暴节奏仍是每 6.7 秒一次（`wait time 1010ms`，首个 5978ms）。

但这一轮并非白跑：`ProbeMask=15` 直接证明 14.x 上 VCN 通道走的是 **X5000 自己的 `AMDHWChannel`**，真钩点就是：

```
__ZN27AMDRadeonX5000_AMDHWChannel14waitForHwStampEj
```

### 下一版设计要点

1. 钩点改到 X5000 的 `waitForHwStamp`（带 `self` 指针，可按 (self,stamp) 精确定位到具体通道，无需写死通道号）。
2. **返回值不自猜**：v1 直接返回 0，但该函数返回类型在符号里不可见（可能是 `bool`、也可能是 `UInt32` 状态码，0 的含义相反）。改为自校准——先观测原函数在“快速返回”时的返回值并存为成功样本，超时后回放这个样本值。
3. 超时用耗时判定（`mach_absolute_time`），不用返回值猜。
4. 先记录 `self / stamp / ret / elapsed`，按 (self,stamp) 连续 2 次超时才进入旁路，避免误伤初始化路径。
5. 事件机层猜测符号保留但不再依赖（`EventStampHooked=0` 即说明无效）。
