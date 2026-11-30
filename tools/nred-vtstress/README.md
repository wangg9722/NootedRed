# nred-vtstress：VCN 硬解压测

把「VCN0Dec 新解码会话上线后首笔提交不 retire」这类偶发挂死，做成可反复施压、可观测的压测。

## 构建

```bash
./build.sh            # clang -O2 -fobjc-arc，产物 ./vtstress
```

## 用法

```
./vtstress <文件> [--frames N] [--loops N] [--churn N] [--quiet]
  --frames N   本次最多解 N 帧（0 = 整段）
  --loops  N   整段重复 N 次
  --churn  N   每 N 帧丢掉解码会话并重建（模拟新的 VTDecoderXPCService 上线，会触发 VCN 固件重载）
```

输出最后一行：`frames=… secs=… fps=… pid=…`。4K60 HEVC Main10 单路约 40–60 fps、用户态 CPU <1s，
可据此判断走的是硬解（软解会占用大量 CPU 且 fps 极低）。

## 已跑的压测矩阵（2026-11-30，14.8.9 / Renoir / 0.9.7）

| 场景 | 参数 | 结果 |
|---|---|---|
| 单路 4K60 Main10 | `--loops 1` | 390 帧 29 fps，无复位 |
| 两路并发 | `--loops 2` ×2 | 各 780 帧 42 fps，无复位 |
| 两路并发 + 高频重建会话 | `--churn 2 --frames 40` ×3 | 各 40 帧，无复位 |
| 会话反复重建（单进程） | `--churn 1 --frames 60` | 60 次重建，无复位 |
| 重建窗口与持续提交碰撞 | A `--churn 1` + B `--loops 3` | A 40 次重建 + B 1170 帧，无复位 |
| 8K60 HEVC（超规格） | `--frames 5` | 解码器直接拒绝（0 帧），无复位 |

结论：并发、会话抖动、固件重载窗口碰撞都不足以复现；挂死更像「初始化时序上的极小概率竞争」，
需要长时间累积尝试（见下）而不是短时高压。

## 长跑（soak）

```bash
./soak.sh <片源> <间隔秒> <每次帧数>     # 默认每 240s 解 20 帧 4K，日志 /tmp/nred-soak.log
```

配合 `tools/nred-forensics`（root 守护，挂死瞬间抓栈与 ioreg），一个开机周期里就能积累上千次
会话初始化；真撞上时同时拿到「第几次初始化 / 当时进程组合 / WindowServer 与解码器栈」。
