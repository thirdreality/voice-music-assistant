# Linux Voice Assistant · v1.2.7 问题跟踪与验收

2026-12-14 核对了 [GitHub Issues](https://github.com/thirdreality/voice-music-assistant/issues) 和 [Pull Requests](https://github.com/thirdreality/voice-music-assistant/pulls)。当时共有 26 个 Issue、11 个 PR，其中 11 个 Issue 和 2 个 PR 仍开放。下表记录本地判断，GitHub 状态以原帖为准。

**2026-12-14 本轮进度。** 已验证第 1 至 7 项中的板上处理、HA 实体、配置保存和基础语音链路。真人远场、断电、HA 主机重启、官方复核及长稳仍待验证。第 8 项 PR #29 暂缓。GitHub 保持原状。

本次涉及 `tr-afe` 的头文件和静态库。请先重编 `tr-afe`，再重编 `linux-voice-assistant-cpp`，确保依赖新头文件的对象同步更新。下列离线记录来自 Buildroot ARM64 交叉编译与 QEMU，未使用办公室音箱发声。新增设置默认均为 0，不需要迁移已有配置。

## 2026-12-14 刷机后实测

办公室音箱运行 1.02.07，基于 `f78660783` 和本轮未提交改动。板上运行的 LVA 和回放工具均与 18:58 的 Buildroot 产物 SHA-256 一致，摘要前缀分别为 `61ec985c81b7` 和 `6cd49a4dcde0`。HA Core 2026.12.2，Next-generation voice、Cloud STT v2 关闭，未安装 Voice Support。以下记录区分正式服务、板上测试程序与虚拟音频输入。

| 项目 | 结果 | 验证边界 |
| --- | --- | --- |
| #35、#5、#32 | 固件自带回放工具跑完 288 组。唤醒、增强、原始共 864 份输出与本地 QEMU 逐字节一致。201,600 帧中处理超过 10 ms 的帧为 0，最大 9.622 ms | 回放计时不含实际声学采集与网络传输。尚未验证真实远场或 xAI STT |
| #37 | 真实 HA 本地 Whisper 对两次合成问时均完整转写，每次 1 个管线、1 个回答，无循环。0 / 6 dB 时，HA 的 VAD 结束到 STT 返回分别为 2440.86 / 2459.53 ms，STT 返回到意图启动为 0.41 / 0.42 ms。板端 debug 分段日志可读 | 每档仅 1 次，不足以评价增益对准确率或时延的影响 |
| #36 | 正式服务通过 HA 在 Alexa 和 Okay Nabu 之间切换 12 次，PID 未变，切换后采集均在线，切换前后模型映射各 4、文件描述符各 36，RSS 从 21,876 增至 22,452 KiB。另用板上测试程序切换 1,000 次，退出模型作用域后残留映射为 0 | 仍需长时间待机并区分整机与进程重启 |
| #25 | HA 写入 6 个新设置，确认落盘，重启语音服务约 3.6 秒后 HA 已恢复。读回全部正确，27 个实体可用，设备、实体与 MA 播放器标识未变。恢复默认值后再次核对 | 未断电、未做保留数据升级 |
| #30 | 通过 HA 播放静音 WAV，暂停、恢复、停止均成功。主路日志中 Okay Nabu / Stop 从 0.850 / 0.500 切换至 0.923 / 0.812，停止后回到 0.850 / 0.500 | 使用虚拟音频输出，未统计真实回声误停与打断率 |
| #15 | 单独重载此音箱的 HA ESPHome 集成 3 次，均恢复实体和唤醒配置，音箱 PID 未变。另在板上运行 TCP 订阅重叠回归通过 | 没有重启整台 HA 或切断网络 |
| #31 | 两槽复核设置可读写，板上前缀测试程序覆盖双路对齐及播放绕过 | 真实 HA 只走普通 Assist，尚未验证官方复核服务 |

语音与播放测试使用板上原版程序临时切换至隔离的 PulseAudio 虚拟输入、输出，测试音量 10%。合成口令为 “Okay Nabu, what time is it”。测试后已恢复默认 ALSA 服务、Okay Nabu、麦克风开启、原音量 50% 和全部 6 个设置的默认值。HA 与 MA 均空闲，无残余定时器。对真实 ALSA 四通道 16 kHz 采集连续抽样 300 次，全部为 RUNNING，应用读指针持续推进，观测的最大可读积压为 320 帧（20 ms，缓冲容量 500 ms）。未保存办公室录音。短时抽样无法证明长期零丢帧。

## 基线和处理顺序

- 分支 `linux-voice-assistant`，远端 `308512041`，本地 `f78660783`，相差 7 个本地提交。办公室音箱已核对运行程序与该版本镜像的 SHA-256。两版固件都可能显示 1.02.07，复测要记录提交号和构建时间。
- 办公室 HA Core 2026.12.2，ESPHome Native API 1.15。实测后已恢复原版 HA，Next-generation voice 和 Cloud STT v2 均关闭。仓库内的 [HA 补丁](patches/ha-core-2026.12.2/) 需单独应用。普通 Assist 和启用复核的结果分开统计。
- P0 影响基本可用性或稳定性，P1 影响主要交互，P2 为专项回归或可选体验。执行顺序沿用本轮排查计划。第 3 项需要长时间观察，可在其他测试间隙单独计时。

| 顺序 | 优先级 | GitHub | 当前结论 | 下一项可验收结果 |
| --- | --- | --- | --- | --- |
| 1 | P0 | [#35](https://github.com/thirdreality/voice-music-assistant/issues/35)、[#5](https://github.com/thirdreality/voice-music-assistant/issues/5)、[#32](https://github.com/thirdreality/voice-music-assistant/issues/32) | 已加可选补偿，实机转写待测 | 区分全零、弱语音和选路差异，拿到同一命令的分段录音指标 |
| 2 | P1 | [#37](https://github.com/thirdreality/voice-music-assistant/issues/37) | 已加分段计时，识别耗时待实测 | 分离上传尾部、VAD、识别和意图耗时 |
| 3 | P0 | [#36](https://github.com/thirdreality/voice-music-assistant/issues/36) | 换模及采集恢复通过，待长稳 | 分开跟踪进程崩溃与整机重启 |
| 4 | P1 | [#25](https://github.com/thirdreality/voice-music-assistant/issues/25) | 已复现并修复启动覆盖，断电待测 | 对比重启、断电和保留数据升级后的配置及播放器身份 |
| 5 | P1 | [#30](https://github.com/thirdreality/voice-music-assistant/issues/30) | 支持两槽与 Stop 独立覆盖 | 分别验证唤醒词、Stop 误触和有意打断 |
| 6 | P2 | [#15](https://github.com/thirdreality/voice-music-assistant/issues/15) | 已修复新旧语音连接重叠时的漏订阅 | HA 重启、断网后自动重连并完成一轮 Assist |
| 7 | P1 | [#31](https://github.com/thirdreality/voice-music-assistant/issues/31) | 已加独立复核阈值，待 HA 联调 | 核对接受、拒绝、播放绕过及不支持词的行为 |
| 8 | P2 | [PR #29](https://github.com/thirdreality/voice-music-assistant/pull/29) | 按要求暂缓，未纳入本轮 | 物理按键单次反馈，连续按键不叠音 |

### 1. 远场 STT 与全零音频

先按原帖分别保留证据。#35 使用 xAI STT，用户报告 RMS −55.2 dBFS、峰值 −36.6 dBFS、零样本 33.6%。#5 涉及更早固件和不同采集路径。#32 在旧版录到全零音频，[升级后仍有识别失败](https://github.com/thirdreality/voice-music-assistant/issues/32#issuecomment-7513365007)，尚无证据表明新版仍是全零。不能按同一根因结案。

**代码入口。** [WebRtcProcessor.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/WebRtcProcessor.cpp) 分别处理 `wake_gain_` 和 `speech_gain_`。[GainControl.cpp](../buildroot/package/thirdreality/tr-afe/src/GainControl.cpp) 中 STT 目标为 −32 dBFS，受噪声、峰值及增益上限约束。上次修改的 0.5 增益下限仅用于非播放期间的唤醒语音。[AudioCapture.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/AudioCapture.cpp) 将增强语音和原始麦克风音频分别送入双路缓冲。先确认 HA 选了哪一路，避免改错增益。

**2026-12-14 离线基线。** 在 QEMU 下运行本次构建的 ARM64 [afe_pcm_replay](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/tools/afe_pcm_replay.cpp)。使用 [1.wav](../buildroot/package/thirdreality/pyopen-wakeword/src/tests/okay_nabu/1.wav) 和 [2.wav](../buildroot/package/thirdreality/pyopen-wakeword/src/tests/okay_nabu/2.wav) 各 2 秒。按整段 RMS 缩放，前置 5 秒静音，再按条件对全程叠加 −65 dBFS 高斯白噪声，NumPy 随机种子 35。两路麦克风输入相同，参考通道置零，16 kHz、S16_LE、每帧 10 ms。每组独立启动，使用 `legacy`，降噪档位 0 和 2，三档语音电平加无语音对照，共 32 次。下表为默认降噪 2 时最后 2 秒 `.speech.pcm` 的整体 RMS，单位 dBFS。

| 叠加噪声前的语音 RMS | 无额外噪声，样本 1 / 2 | 加噪后，样本 1 / 2 |
| --- | --- | --- |
| −45 | −29.7 / −30.7 | −35.4 / −33.7 |
| −60 | −36.8 / −37.1 | −38.7 / −38.2 |
| −75 | −40.8 / −41.3 | −53.2 / −54.4 |
| 无语音 | 全零 / 全零 | −58.7 / −58.7 |

最弱一组加噪后仅比纯噪声对照高 5.5 和 4.3 dB。这个差值是两次输出的整体电平差，不能当作语音信噪比。结果接近 #35 的一个指标，未经过真实房间、HA 或 STT，尚未复现用户的转写失败。

**离线复测。** HA 新增 `STT Speech Boost (dB)`，0 至 12 dB。只补偿设备增强通道的语音检测窗口，沿用峰值与 RMS 限制，播放期间关闭。初测发现启动时的稳态噪声会短暂触发补偿，已将补偿延后至噪声估计预热结束。HA 如果使用原始通道，不会得到这项增益。全零输入也不会被补成有效语音。

按上方 32 组条件，在 `legacy`、`delay-sum` 和 `mvdr` 三种模式分别执行 `afe_pcm_replay --noise <档位> --speech-boost-db <0|6|12> <模式> <输入> <前缀>`。共 288 次。默认 legacy 输出与原始基线逐字节相同。在同一模式内，改变补偿不影响唤醒和原始通道，纯噪声、数字静音对照也保持一致。所有增强输出的绝对峰值不超过 31130。降噪 2、语音 −75 dBFS、加噪 −65 dBFS 的 legacy 结果如下。

| 补偿设置 | 样本 1 输出 RMS | 样本 2 输出 RMS |
| --- | --- | --- |
| 0 dB | −53.2 dBFS | −54.4 dBFS |
| 6 dB | −50.0 dBFS | −51.5 dBFS |
| 12 dB | −45.4 dBFS | −47.0 dBFS |

[FrontendTest.cpp](../buildroot/package/thirdreality/tr-afe/tests/FrontendTest.cpp) 还验证了从增强语音切换到播放的第一帧与未补偿输出一致。该设置只在部分帧生效，整段提升量会低于设置值。建议同一口令先测 0 和 6 dB，按识别成功率与误识别数决定是否启用。尚未复现 xAI STT 空转写，也未确定旧版全零的原因。

**下一轮按以下顺序做。**

1. 固定说话人、口令、位置、识别引擎及语言。先测 1 米和 3 米，条件允许补 5 米。安静、背景电视、本机播放分别记录。每组保留未唤醒和空转写次数。
2. 按[双麦测试方法](tr-afe-dual-mic-test.md)对齐原始麦克风、设备增强语音、上传双路与 HA 输入。记录 RMS、峰值、零样本率、削波率、VAD 起止、首词完整数和正确转写数。复核本机处理与 HA 处理两种选择。
3. **全零**先查采集、静音、通道及 `volume_multiplier`。**增强后变弱**再比较降噪和增益限制。**设备输出正常而 HA 输入异常**优先查上传和选路。只在证据指向设备增益时评估有限幅的补偿设置，避免全局放大底噪。
4. 用相同输入回放修前和修后版本，报告各组成功数及总数。弱语音应改善，同时检查近场削波、背景噪声误识别和播放误唤醒。麦克风静音期间不得检测或上传，已有音乐、TTS 和计时器应继续播放。

### 2. 分解 STT 延迟

按 [#37 完整事件列表](https://github.com/thirdreality/voice-music-assistant/issues/37)中每个事件自身的时间戳重算。HA Yellow、Faster Whisper 的这次记录从 VAD 结束到 STT 返回用了 **6.299 秒**，STT 返回到意图启动约 **0.37 毫秒**。发帖人同时升级了 HA 和固件，单条记录无法归因。

- 固定同一段录音，先对比直接交给识别器和经过 Assist 两条路径，再分别更换固件或识别引擎。采集设备末包、HA VAD 结束、STT 返回、意图开始和 TTS 首声时间。
- 同一时钟内计算分段耗时，冷启动与热运行分开。报告样本数、p50、p95 和空转写次数。确认瓶颈后再决定是否改设备端 VAD 或停流逻辑。

**离线复测。** 仅在 debug 级别打印最近一次音频入队到 VAD_END、VAD_END 到 STT_END、STT_END 到 INTENT_START 的设备端间隔。每轮新请求和连续对话重新计时，缺失事件不补造时长。首段包含回调和传输影响，无法凭它推断 HA 收到末包的精确时刻。[turn_preemption.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/test/turn_preemption.cpp) 覆盖重复 VAD_END、等待转写期间无后续音频上传及单次收尾。未调整 VAD 或超时，尚无提速结论。

### 3. 区分进程崩溃和整机重启

已有 `2a9728f24`、`308512041` 和[专项记录](issue-36-offline.md)。模型切换 1,000 轮无残留映射，仍不能排除固定模型待机崩溃。[另一台设备的报告](https://github.com/thirdreality/voice-music-assistant/issues/36#issuecomment-7661008525)同时出现进程段错误与带有内核异常标记的重启，缺少完整内核栈。

- 固定 Alexa 和 Hey Home Assistant 分别待机，另做换模、播放打断和采集中断恢复。记录启动标识、运行时间、PID、RSS、文件描述符、采集丢帧和崩溃文件。
- 进程重启查退出原因及回溯，整机复位查上次内核记录、看门狗与供电证据。加速压力测试和至少 72 小时自然运行分开报告。未抓到原故障前保留开放。

**离线复测。** 按[离线测试步骤](issue-36-offline.md)完成 1,000 次换模，残留模型映射为 0，崩溃采集测试 5 项通过。采集恢复脚本改为编译工作区 tr-afe，以免链接旧静态库。ALSA 故障注入、本地 STT 停滞、PulseAudio 重连及 7 个麦克风隐私边界均通过。未复现整机复位，未新增看门狗或重启策略，仍需独立完成 72 小时观察。

### 4. 首词、配置与播放器身份

普通 Assist 已在提示音前开流，本地 `8fb3a11fe` 默认预录 400 ms。两阶段复核另有 [HA 裁切补丁](patches/ha-core-2026.12.2/wake-command.patch)，只限制确认后的 STT 裁切位置，保留原始复核时间。两者需分别验收。

| 合成问时间隔 | 修复前唤醒 | 最终版唤醒 | 最终版保留首词 | 最终版整句一致 |
| --- | --- | --- | --- | --- |
| 0 ms | 0/3 | 3/3 | 3/3 | 3/3 |
| 80 ms | 2/3 | 3/3 | 3/3 | 2/3 |
| 200 ms | 3/3 | 3/3 | 3/3 | 3/3 |

上表为板上注入合成语音、启用官方复核的对照。最终版同时加载了 HA 补丁，不能据此单独归因于固件。另有 105 条独立合成唤醒样本，命中从 85 增至 95。紧接问时的另一组从 60 增至 70，两组各有 1 条原本命中的样本回退。待用真人连说复测原版 HA 和补丁版 HA。

- 记录模式、两个唤醒词及灵敏度、Stop 灵敏度、降噪、麦克风静音、Sendspin 身份及 HA 实体映射。分别比较正常重启、断电、保留数据升级。检查文件、运行时和 HA 显示是否一致，必要时对照[选择器补丁](patches/ha-core-2026.12.2/wake-select.patch)。
- 本次重刷后旧 MA 实体不可用，新实体在线。先核实刷机是否清空数据。保留数据时应复用原身份，清空身份文件后重新配对单列。该观察不等同于普通重启丢配置。低音量部分跟第 1 项处理。

**已复现一个独立的配置覆盖问题。** 设置读取后、模型加载完成前，另一写入方更改了 `mic_mute`、`media_muted` 和 `speech_boost_db`。旧启动流程强制写回整份快照，覆盖这些更新。启动默认值只写入从加载到持锁回读期间未变化的字段，唤醒词与模型类型成对检查。离线测试覆盖降噪、Stop 阈值的同字段并发写入和随后显式修改。相同测试修前失败，修后通过，立即停止写入线程再读回也保留新值。首词、混合模型顺序、空选择、Sendspin 身份及媒体静音读回测试通过。该修复无法恢复刷机时被清空的文件，仍需核对真实断电和保留数据升级。

### 5. 播放期间的唤醒和 Stop

[WakeSelection.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/WakeSelection.cpp) 已按主阈值映射副路阈值。主阈值取模型默认值时，副路基准为 0.40。[Stop 的补充报告](https://github.com/thirdreality/voice-music-assistant/issues/30#issuecomment-7462067665)表明也要覆盖朗读期间的误停。

- 分别调整两个唤醒槽和 Stop 的播放覆盖值。未设置时维持现有映射。区分 TTS、音乐和空闲，记录播放器状态及 `linear_aec` 判定，不能只依赖 `far_end`。
- 固定同一段回复与音乐，分别跑无人说话和有意打断。按词和路径记录误触次数、时长、主动打断成功率和延迟。核对更改播放设置不影响空闲阈值，重启后设置保持。

**离线复测。** 新增 `Playback Wake Word 1/2 Cutoff` 和 `Playback Stop Word Cutoff`。0 沿用主阈值与原有副路映射。非零时，数值越高，需要越强的匹配，默认两路共用。另有 9 个默认禁用的高级实体，可单独指定两个槽和 Stop 的 TTS 主路、音乐线性副路、TTS 线性副路阈值。前景播报期间优先使用 TTS 设置，结束后恢复背景音乐或空闲设置。播放器、公告、Sendspin 或音频前端报告播放时切换。[wake_selection_test.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/test/wake_selection_test.cpp) 已覆盖混合引擎、交换槽位、Stop、回到空闲和 101 个旧映射点。真实打断率与误停率待测。

### 6. HA 重启和断网重连

[ApiServer.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/protocol/ApiServer.cpp) 已启用 TCP 保活。按[原用户的重启步骤](https://github.com/thirdreality/voice-music-assistant/issues/15#issuecomment-5696812530)先只重启 HA Core，另测集成重载、网络中断和旧连接未正常关闭。记录 6053 连接数、Hello 响应耗时和恢复时间。每轮须无需重启音箱即可恢复实体、完成语音及媒体控制。失败时先留存连接状态和日志。

**已复现订阅重叠。** 新 HA 先请求语音，旧连接稍后断开。原来新连接仍可访问实体，却收不到语音。现在旧语音连接意外断开时，仅对仍有被拒绝订阅的连接发起断开，让客户端重连并显式订阅。旧连接主动退订时，留 500 ms 供 HA 更新订阅标志。若届时仍无语音订阅者，同样让等待中的客户端重连，即使旧套接字仍在线。不提升观察连接的权限，不转发旧会话音频。已取消订阅的客户端和纯诊断连接保持在线。[voice_owner.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/test/voice_owner.cpp) 用本地 TCP 套接字复现，修后连续通过 5 轮。重连由模拟客户端发起，真实 HA 自动重试与断网等待时间仍待测。

### 7. HA 两阶段唤醒

[PR #34](https://github.com/thirdreality/voice-music-assistant/pull/34) 已合入。空闲时发送最多 1.5 秒唤醒前缀，播放期间绕过复核。[实现说明](../buildroot/package/thirdreality/linux-voice-assistant-cpp/README.md)与[官方 Voice Support](https://www.home-assistant.io/integrations/voice_support/)可供核对。

- 已在 Voice Support 0.3.1 验证 Okay Nabu 的接受与拒绝。拒绝后无 STT、无播报，下一次能唤醒。Alexa 已测普通 Assist 回退。这些实测基于本轮调整前的固件。
- 补测 Hey Jarvis、Hey Mycroft、混合不支持词、服务暂时不可达、播放绕过与 Cloud STT v2 选路。验证复核拒绝安静退出、合法命令仅执行一次、断连或静音不复用旧音频。确认播放优先于复核，恢复空闲后按订阅状态选取阈值。公开版可用性还需在实际发布后确认。

**离线复测。** 新增 `Verified Wake Word 1/2 Cutoff`。HA 请求唤醒前缀、设备空闲并使用 HA 后端时生效，播放时优先用播放阈值。Stop 与线性副路不会应用复核阈值。仅达到宽松复核阈值的命中必须带有对齐的非空前缀。离线测试覆盖丢帧、前缀过期、取消复核及播放切换，这些情况下丢弃该命中，不触发提示音或上传。已验证两槽独立读回、原始与增强通道前缀对齐、播放绕过、本地首词。订阅标志属于整个连接，不能据此确认 HA 支持某个词。混用未支持的词时，建议该槽保持 0。

### 8. 按键提示音（暂缓）

[PR #29](https://github.com/thirdreality/voice-music-assistant/pull/29) 当前补丁通过 `git apply --check`，尚未做集成构建。优先检查 [Runtime.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/app/Runtime.cpp) 与 [tr-buttond](../buildroot/package/thirdreality/tr-buttond/src/tr-buttond.cpp) 的相对调节、旧版绝对调节和脚本回退三条路径。

建议提供可关闭的按键声，避免快速连按反复创建播放进程。实测 Home、音量键、连续按键、音量边界、音乐和 TTS 并发。确认一次按键不重复响，HA 调音量、语音调音量和自动压低音乐不触发按键声。

## GitHub 收尾清单

| 项目 | 建议动作 |
| --- | --- |
| [#27](https://github.com/thirdreality/voice-music-assistant/issues/27#issuecomment-7536632554) | 用户确认 1.2.6 修复超时无响应，可建议关闭。延迟继续跟踪 #37。 |
| [#28](https://github.com/thirdreality/voice-music-assistant/issues/28#issuecomment-7521989580) | [PR #26](https://github.com/thirdreality/voice-music-assistant/pull/26) 已显式发送单位音量倍率，已有用户确认，可建议关闭。保留 #32 的独立调查。 |
| [PR #24](https://github.com/thirdreality/voice-music-assistant/pull/24) | 早期版本已通过 `0313f54ed` 合入。最新头部 `f268d75a7` 的 10 个文件中 8 个与当时合入结果一致。核对 Satellite.cpp 和 Satellite.h 的公告抢占、提示音失败和本地监听差异后，向作者说明整合情况。避免整份重复合入。 |
| [PR #33](https://github.com/thirdreality/voice-music-assistant/pull/33) | 已合入。音乐播放期间回归语音灯效，结束后恢复音乐灯效。 |
| [PR #34](https://github.com/thirdreality/voice-music-assistant/pull/34) | 已合入，剩余工作见第 7 项。 |

## 复测记录格式

每轮记录日期、提交号、固件构建时间、HA 与 MA 版本、管线、模型、距离、噪声、样本数、结果、未覆盖项和下一步。实机播放默认音量 10%，结束后确认原服务和设置已恢复。只保存必要的脱敏指标，文档中不放凭据或原始对话。
