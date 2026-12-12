# nred-vcnguard — VCN0Dec 复位风暴收敛守护

## 它解决的是哪一段

见 `docs/freeze-2026-12-01-sticky-wedge.md`。简版因果：

1. VCN0Dec 偶发挂死（约 1e-4 / 会话初始化，无法稳定复现）；
2. 驱动做 FullAsicReset，但**复位前的 pending stamp 队列没有被清理**；
3. 新提交继续等那个永不 signal 的旧印章 → 1010ms 超时 → 再复位，**每 6~7 秒一次**；
4. 风暴期间 WindowServer 主线程卡在 Metal 提交流上，120s 无 checkin 被 watchdog 杀掉；
5. 风暴的唯一出口是**解码会话被销毁**（实测：缩略图请求超时释放后立即停止）。

本守护不去碰第 1 步（那需要内核侧修），只保证第 3 步不能自我续命：
检测到「同一通道短时间内连续挂死」，就进入隔离窗口，**持续清掉 VTDecoderXPCService**，
使新的解码会话起不来、没有新提交去喂这个已经坏掉的印章队列。

## 边界（必须明确）

- 不修改内核、不改 boot-args、不关闭 VCN；隔离窗口结束自动恢复，视频回到硬解。
- 代价：隔离期内视频解码/缩略图会失败，回退软解（不影响播放器正常出画面）。
- 不修复根因：如果挂死发生在**已经在解码的长视频会话**中，杀掉解码器会中断该次播放。
- 无法覆盖非 VTDecoderXPCService 的解码宿主（如进程内自建 VideoToolbox 会话）。

## 部署

```sh
sudo install -m 755 tools/nred-vcnguard/vcnguard.sh /usr/local/bin/nred-vcnguard.sh
sudo install -m 644 tools/nred-vcnguard/com.nred.vcnguard.plist /Library/LaunchDaemons/
sudo launchctl bootstrap system /Library/LaunchDaemons/com.nred.vcnguard.plist
```

卸载：

```sh
sudo launchctl bootout system/com.nred.vcnguard
sudo rm /Library/LaunchDaemons/com.nred.vcnguard.plist /usr/local/bin/nred-vcnguard.sh
```

## 参数（环境变量）

| 变量 | 默认 | 含义 |
| --- | --- | --- |
| `NRED_VCNGUARD_WINDOW` | 120 | 判定窗口（秒） |
| `NRED_VCNGUARD_THRESHOLD` | 2 | 窗口内挂死次数达到即隔离 |
| `NRED_VCNGUARD_QUARANTINE` | 300 | 隔离时长（秒） |
| `NRED_VCNGUARD_LOG` | `/var/log/nred-vcnguard.log` | 守护日志 |

## 验证

回放真实现场（不会真的杀进程）：

```sh
NRED_VCNGUARD_LOG=/tmp/vg.log \
  bash tools/nred-vcnguard/vcnguard.sh --replay \
  /var/log/nred-forensics/20261201-sticky-wedge/kernel-live-snapshot.log --dry-run
```

预期输出（2026-12-01 现场，17 次挂死）：

```
TRIP #1: 2 次 VCN0Dec 挂死在 120s 内；进入 300s 解码隔离
DRYRUN would kill VTDecoderXPCService: 1386 1500
```

若隔离已经生效却仍出现新挂死（间隔 ≥30s），会写一条 `ESCALATE:`——这表示清解码器不足以致停，
需要把该现场交回内核侧收敛（复位后清理 pending stamp / 降级为 per-engine reset）。

## 日志

- `/var/log/nred-vcnguard.log`：状态机动作（start / TRIP / killed / ESCALATE）
- `/var/log/nred-vcnguard.err`：`log stream` 的 stderr
