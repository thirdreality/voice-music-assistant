# #36 离线排查与实机验证

2026-12-13，基于 linux-voice-assistant 分支 610108f11 和本次工作区改动。对应 [原帖](https://github.com/thirdreality/voice-music-assistant/issues/36) 与 [第二台设备的记录](https://github.com/thirdreality/voice-music-assistant/issues/36#issuecomment-7661008525)。

原帖第一份 SIGSEGV 的 PC 和权重指向 Alexa 模型的量化卷积输出写入。内核运行时间在该次故障前后连续。其他记录还有 WebRTC 和应用进程段错误，以及整机重启。离线尚未复现原帖固定模型待机时的非法写入，也没有上一轮内核调用栈。以下修复都有各自的复现条件，不能据此关闭 #36。

## 离线验证

| 检查 | 结果 |
|---|---|
| 双路模型生命周期 | 主路、线性 AEC 路各保留一份 stop，交替加载 Alexa 与 Hey Home Assistant。用旧 TfliteRuntime 切换 50 轮后退出两个线程，仍保留 102 个模型映射。修复后 1,000 轮残留 0 个 |
| 固定模型待机 | ARM64 QEMU 下，两路独立提取特征并推理 Alexa 和 Hey Home Assistant，主路另跑 stop。每个版本、每路各输入 3,600 秒 16 kHz 合成静音和不同幅度噪声。两路唤醒分数摘要与修改前一致，未出现 SIGSEGV |
| 模型兼容性 | 10 个内置 microWakeWord 模型各使用 30 秒相同输入，wake_word_dump 输出逐字节一致。混合模型、101 档灵敏度和空选择回归通过 |
| 运行时检查 | 600 秒双路输入通过 ASan 和 UBSan。预编译 TFLite 库内部没有插桩。QEMU 下 LeakSanitizer 无法正常退出，关闭该项后独立统计 /proc/self/maps |
| 缺少 TFLite 符号 | 用测试库模拟缺少 TfLiteModelCreateFromFile，旧版退出码 139，修复后工具返回 1 并打印缺失符号 |
| PulseAudio 断开重连 | 隔离的空音频服务中，旧版 3 次有 2 次无法退出。新增断言也抓到尚未归还片段就处理下一轮事件。修复后连续 6 次通过，完整采集回归另通过一次。默认设备使用 ALSA |
| 采集、麦克风静音和启动 | ALSA 打开失败、读取失败、超时各 10 次，本地 STT 断流和 5 个静音边界通过。16 项启动与网络脚本测试通过 |
| 日志归档 | 5 项隔离脚本测试通过。固件 BusyBox 的 sh 和 awk 回放原帖日志，能取出 PC、FAR、映射偏移和寄存器。pstore 挂载与文件内容使用模拟数据 |
| 内核 | 分离 die 与 panic 通知节点。用本地内核注册逻辑模拟两条链及注册失败，旧版串链和回滚检查失败，修改后通过。使用相同内核配置交叉编译 Image.gz 成功，尚未启动实机 |

在已有 Buildroot 构建的仓库根目录可运行以下回归。

```sh
L=buildroot/package/thirdreality/linux-voice-assistant-cpp
python3 "$L/test/run_target_test.py" "$L/test/wake_lifetime_test.cpp" "$L/wakewords/microwakeword" 1000
python3 script/tests/run_capture_recovery.py
python3 script/tests/test_speaker_crash.py -v
```

## 实机复现顺序

1. 先保留当前固件基线，记录设备版本、唤醒词、供电、HA 连接状态和故障时间。默认 ALSA、无音乐、固定一个唤醒词，分别观察 Alexa 与 Hey Home Assistant。若能复现，保留该台设备和原供电做对照。
2. 先验证用户态改动，保持内核和 CPU 策略不变。测试包限匹配当前开发分支依赖的 TRSPK 板，含 LVA、S04speaker-crash 和 S99ha-speaker。验证要使用新版服务监控脚本启动 LVA。S04 在开机时挂载 pstore，单独更新应用无法验证开机归档。内核 Image.gz 是独立编译产物，不能直接当作升级包。
3. 首轮不切换模型。另开一轮反复切换唤醒词，观察驻留内存和映射数是否随轮数增长。检查唤醒、停止词、连续对话和麦克风静音。若需要播放，音量限定为 10%。
4. 复现离线后先保留现场，避免再次重启覆盖记录。比较故障前后的 boot_id、uptime 和 LVA PID。boot_id 改变表示整机重启。boot_id 相同且 PID 改变表示服务重新启动。两者都不变且 HA 离线，需在重启前获取线程状态、采集状态和 HA 连接日志。
5. 保留用户态对照结果后，单独验证含内核改动的固件，检查重启原因和上一次内核栈。低频偶发问题建议持续观察至少 72 小时。

板上只读检查命令如下。

```sh
cat /proc/sys/kernel/random/boot_id /proc/uptime
grep ' /sys/fs/pstore ' /proc/mounts
ls -l /sys/fs/pstore /data/speaker-crash
pid=$(cat /var/run/thirdreality/voice-assistant.pid)
if [ -n "$pid" ] && [ -r "/proc/$pid/status" ]; then
    grep -E '^(State|VmRSS|Threads):' "/proc/$pid/status"
    grep -c '\.tflite' "/proc/$pid/maps"
    cat /proc/"$pid"/task/*/comm
fi
```

`voice-fault.log` 由监控脚本发现意外退出并重新拉起进程时生成，依赖内核环形日志中仍有这一轮 LVA 的异常记录。首行是故障所在的 boot_id。采集线程名为 `lva-capture`，两路唤醒线程为 `lva-wake` 和 `lva-wake-aec`。断电、进程卡死或内核直接重启都可能没有这份文件。

`last-reset.log` 记录由 kernel_panic 或 watchdog_reboot 引导的新一轮 boot_id、挂载结果和本轮找到的文件名。以该清单为准，目录里可能保留较早的记录。原始 ramoops 文件可能包含设备信息，归档仅保存在板上受限目录，公开分享前请脱敏。
