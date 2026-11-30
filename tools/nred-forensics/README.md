# nred-forensics：GPU 挂死瞬间取证

以往我们只有 panic 之后的尸检（gpuRestart 转储 + panic 日志），拿不到挂死当时进程侧的状态。
这个守护进程监听 `/Library/Logs/DiagnosticReports` 里新出现的 `*.spin` / `*.gpuRestart` / `*.panic`，
在重启之前的那 1~2 分钟窗口里把现场抓下来。

## 安装

```bash
sudo install -m 0755 tools/nred-forensics/nred-forensics.sh /usr/local/bin/nred-forensics.sh
sudo install -m 0644 tools/nred-forensics/com.nred.forensics.plist /Library/LaunchDaemons/
sudo launchctl bootstrap system /Library/LaunchDaemons/com.nred.forensics.plist
```

## 卸载

```bash
sudo launchctl bootout system/com.nred.forensics
sudo rm -f /Library/LaunchDaemons/com.nred.forensics.plist /usr/local/bin/nred-forensics.sh
```

## 产物

`/var/log/nred-forensics/<YYYYmmdd-HHMMSS>/`，保留最近 10 份：

| 文件 | 内容 |
|---|---|
| `trigger.txt` | 触发的报告文件 |
| `boot-args.txt` / `kextstat.txt` | 当时的启动参数与驱动版本 |
| `ioreg.txt` / `ioaccelerator.txt` | 完整 ioreg 与加速器子树（含全部 `NRed*` 属性） |
| `ps.txt` / `ps-gpu.txt` | 全量进程与解码/窗口相关进程 |
| `ws.sample.txt` | WindowServer 调用栈（确认是卡在 Metal/GPU 等待还是别的死锁） |
| `vtdecode-<pid>.sample.txt` | 每个 VTDecoderXPCService 的调用栈（同名的有多个，必须按 pid 抓） |
| `kernel-8m.txt` | 触发前 8 分钟内核日志 |
| `vcn-8m.txt` | 触发前 8 分钟 VCN / GPURestart 相关日志 |

## 注意

- 必须由 root 运行：`sample` 抓 WindowServer 需要权限；用同名匹配（`sample VTDecoderXPCService`）会因多实例失败，所以脚本按 pid 采样。
- 脚本自身的触发逻辑可以用临时目录空跑验证：`NRED_FORENSICS_WATCH=/tmp/w NRED_FORENSICS_OUT=/tmp/o ./nred-forensics.sh`。
