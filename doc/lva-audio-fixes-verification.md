# 下一版语音和音乐修复验收

2026-12-09

本轮按采集、静音、抢占、唤醒选词、首词、连续对话、混音、Sendspin、HA 主动问答、多客户端、双麦、队列的顺序修改。每项均在对应的本地模拟通过后单独提交。下表记录本地能够证明的行为及仍需设备验证的部分。代码范围为本地分支 `linux-voice-assistant` 的 `16327aeb2360..75c6e255a`。HA 行为对照 Core 2026.12.1，官方 ESP32 音箱行为对照 Voice Preview Edition 26.9.0 稳定版。本轮测试使用虚拟输入、PulseAudio 空音源/输出和 mpv 空输出。下表中涉及设备扬声器的验收均使用 **10%** 音量。

| 项 | 提交 | 本地验证 | 真机或 HA 验收 |
|---|---|---|---|
| 1 采集断流 | `d6ce7376d` | 注入 ALSA 打开失败、读失败、读停滞，各 10 次。检查静音、无重复句柄和本地 STT 丢弃半句。私有 PulseAudio 服务停启后重新采集。 | 实际声卡与 Pulse 服务恢复后再说一句。记录恢复秒数、HA 是否一直在线、背景音量是否恢复。 |
| 2 麦克风静音 | `47a291d3c` | 热更新只写音量、字段类型错误、GPIO 初始化、配置损坏和首次出厂分支。检查设置落盘和板包安装的启动脚本。 | 从已静音重启，改音量，核对实体、指示灯及 HA 零 PCM。分别在音乐、公告、本地 TTS、响铃时切换，原播放照常。 |
| 3 播放抢占 | `d53bdbcfe` | 真实 Satellite 搭配假播放器，四种本地提示音、铃声和 HA 迟到事件次序各重复 10 次。 | 响铃时一次唤醒并提问，单说停止词只停铃。语音转写结束后插入公告，核对实际声音及下一次唤醒。 |
| 4 唤醒词 | `0c8344e6c` | 真实内置 micro/open 模型按两种顺序加载，核对槽位阈值、播放辅助阈值、清空后保留停止词、失败候选及保存后读回。 | 歌曲播放中 A 换 B、清空并重启。比较同词不同灵敏度的命中及误触，用实际录音标定辅助阈值。 |
| 5 首词 | `82d5e05d9` | 逐样本比较普通、HA 复核、播放中绕过复核三条路径的双路 PCM。用异步提示音失败重现并修复本地丢弃已收首词的路径。 | 两人各在 1 米和 3 米处测试安静及本机播歌两种环境，每种组合连说 10 次。分别记录总尝试数、成功唤醒数、保留首词数和成功执行数。固定电视片段至少 2 小时记录误触数。 |
| 6 连续对话 | `85bab16be` | 真实本地 TTS 与会话动作模拟，另用三份合成 yes/no 在开麦后 0、200、800 ms 输入。ARM Whisper tiny.en 的 9 组均取得目标词，其中一组重复了 no。检查新对话与追问链的会话 ID、提示音与尾声负例。 | HA 和 3R 模式各做三轮追问、两次独立唤醒及 TTS 播完抢答，记录实际听感、灯效、短答原词和转写。区分开麦前的等待和开麦后的识别。 |
| 7 音乐音量与恢复 | `3fa9c4188` | 两种占用结束次序、公告失败、面板暂停/恢复、媒体静音中改音量、重启设置。断言渐复和来源选择。 | mpv 电台和 Sendspin 各做公告、答复、铃声重叠，期间暂停/切歌。语音可听清，音乐只在最后一个占用结束后渐复。 |
| 8 Sendspin 卡播 | `81a06bff3` | 连续五次完整零写入只触发一次恢复，第二轮可再次恢复。在私有空输出上 16/48 kHz 各完成帧对齐的部分写入。此次切换采样率走了排空超时后重开流的路径。 | Music Assistant 连播 60 分钟，制造一次短时输出阻塞，记录恢复耗时、重放旧声音及正常段掉音。 |
| 9 HA 主动问答 | `4dbd1310a` | QEMU 模拟提问、权限撤销、静音和本地模型未就绪。固定 Core 的实际问答及中止方法配合模拟 STT，匹配 yes 并在拒答时返回 no_answer。 | 用 HA 自动化检查回答的 id、sentence 和无回答报错。切换后端并重载集成后核对实体能力。在严格本地与静音模式确认麦克风上行 PCM 字节数为零。 |
| 10 会话所属连接 | `1373ede11` | 用两个本地 Native API 客户端及重新连接的客户端，核对音频/动作接收者、回复归属、旁观者或 HA 先断开、重订阅、异步选词配置撤销。提问提示音播完到开麦之间再次订阅、换客户端或静音，检查回执、是否打开麦克风与回答的去向。 | 保持诊断客户端在线，实际 HA 重启再连。下一次唤醒即可使用，动作只执行一次。仅断开诊断端时音乐照常播放。 |
| 11 双麦切换 | `bc96b8bf8` | 双轨输入模拟主麦失效、主麦恢复且次麦失效。检查 delay-sum、MVDR 与实际 ALSA 采集路由参数。 | 可选双麦模式在 10% 播放中分别遮挡两路，结合通道健康指标和 PCM 复核。默认 legacy 也做一次有/无回采的回归。 |
| 12 本地队列 | `7cf350c46` | HA 命令和 mpv 空输出模拟 A 后追加 B、暂停追加、公告、替换、停止和空队列。 | HA 界面在本地播放时追加 B，听 A 是否完整、B 是否按序播出。另行确认 Music Assistant 群组播放仍由其队列控制。 |
| 13 麦克风快速切换 | `27f3fdccb` | 在修复前的 ALSA 在途帧和 Pulse 半帧上均重现旧 PCM 标记泄入输出。修复后五种跨边界用例通过，30 次采集打开失败、读失败和读停滞的回归也通过。 | 在播放时快速切换两次，再开麦说一个不同的词。检查 HA 双路 PCM、唤醒日志与实际听感。 |
| 14 唤醒词清单与灵敏度 | `75c6e255a` | 混放合法和损坏的 manifest，检查合法词仍能列出和加载。检查 0% 到 100% 共 101 个设置对应的播放辅助阈值单调变化，核对内置模型默认工作点。 | 更换两种词分别测安静与自播放，记录命中、误唤醒与灵敏度档位。 |

## 可观察的行为变化

- 3R 严格本地模式收到 HA 主动提问时，结束等待并返回无回答，麦克风上行 PCM 字节数为零。在后端选项中显式允许 HA 接收这些回答后，普通本地唤醒仍使用 3R。
- 首个成功订阅语音的已认证连接接收本轮 PCM 和本地语音动作。诊断端可继续订阅实体。需要接管语音的另一客户端要等原连接释放后重新订阅。
- 本机 mpv 支持在当前曲目后追加。Sendspin 群组的曲序继续由 Music Assistant 管理。播放中辅助唤醒保留原先的默认阈值 0.40，实际远场命中率与误唤醒率需要用房间录音测量。

## 固件构建与验证范围

Buildroot 已为 3Reality trspk 重新构建 tr-afe、LVA 和板级脚本包。已逐字节比对 target 中 AArch64 主程序和语音库的 `.text`、`.rodata` 段，并比对安装后的 `setup_env.sh`、`sound-config.sh` 和 `S99ha-speaker`。此次验收范围为本机固件包和模拟测试。整机镜像启动、麦阵列与扬声器、现场 HA 自动化和 Music Assistant 长播均待设备验收。

## 本地复跑

在仓库根目录运行。交叉模拟需要本项目已配置的 Buildroot 工具链及已编译的 LVA，主机安装 qemu-aarch64-static。本地语音合成测试还需要 bubblewrap、espeak、sox 与项目的英语模型。采集和 Sendspin 的音频测试各自启动私有 PulseAudio 服务，并通过私有 Unix socket 连接，可在已有桌面音频服务的主机上运行。

```sh
pkg=buildroot/package/thirdreality/linux-voice-assistant-cpp
python3 script/tests/run_capture_recovery.py
sh script/tests/test_mic_config.sh
sh "$pkg/test/run_local_conversation.sh"
bash "$pkg/test/run_sendspin_stall.sh"
for name in turn_preemption command_prefix_test music_arbitration voice_owner music_queue alsa_routing; do
    python3 "$pkg/test/run_target_test.py" "$pkg/test/$name.cpp" || exit 1
done
qa=$(mktemp -d)
python3 "$pkg/test/run_target_test.py" "$pkg/test/wake_selection_test.cpp" "$PWD/$pkg/wakewords" "$qa/sound.json"
```

双麦合成输入由 tr-afe 的 `tr_afe_test` 执行。以下命令使用与固件一致的工具链单独构建并运行它。

```sh
host="$PWD/output/3reality_trspk/host"
build=$(mktemp -d)
PATH="$host/bin:$PATH" "$host/bin/cmake" -S buildroot/package/thirdreality/tr-afe -B "$build" \
    -DCMAKE_TOOLCHAIN_FILE="$host/share/buildroot/toolchainfile.cmake" -DTR_AFE_BUILD_TESTS=ON
"$host/bin/cmake" --build "$build" --target tr_afe_test
qemu-aarch64-static -L "$host/aarch64-buildroot-linux-gnu/sysroot" "$build/tr_afe_test"
```

Core 问答用例使用 Python 3.12 和 hassil 3.13.1。把 Core 2026.12.1 源码中的 `homeassistant/components` 目录传给 `test/ha_question_core.py`。测试执行该版本的回答匹配、管线中止和结束函数，STT 事件由夹具提供。协议用例使用本机 TCP 回环。音乐队列使用 libmpv 的空输出。

官方对照采用本轮计划固定的版本。[HA Core 2026.12.1](https://github.com/home-assistant/core/releases/tag/2026.12.1) · [Voice Preview Edition 26.9.0](https://github.com/esphome/home-assistant-voice-pe/releases/tag/26.9.0)

## 交给真机验收

1. **隐私和可恢复性。** 已静音重启后播放音乐，修改音量，再快速切换 Mute。记录 GPIO、HA 实体、唤醒/停止词和上行 PCM 字节数。制造一次可恢复的采集服务中断，记下恢复到下一次成功唤醒的秒数。
2. **声学表现。** 固定唤醒词、HA 管线、距离、房间和素材。每次分开记录是否唤醒、录音是否保留首词、意图是否执行。对 3R 本地短答另外记录开麦时刻、转写文本和做出的动作。
3. **问答与多连接。** 同时开着 HA 和一个诊断客户端，覆盖提问播报、播完到开麦的短等待、收音中、等待本地动作回复四个时点。分别切换 HA 的唤醒复核开关、断开诊断端和重启 HA。核对答复归属、无回答的结束结果及下一轮能否唤醒。
4. **音乐与音源切换。** 以 10% 音量播放，分别验证 mpv 追加下一首、公告打断、用户主动暂停和响铃。用 Music Assistant 连播 Sendspin 60 分钟，记下短时阻塞后的恢复时间和正常播放时的掉音次数。
