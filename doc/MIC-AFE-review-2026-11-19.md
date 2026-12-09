# 麦克风 AFE 音频链路审查

整理日期：2026-11-19。设备只读检查与源码审查日期：2026-11-17。

本次审查针对音箱“收音非常差”的反馈，覆盖 PDM 采集、硬件 loopback、播放参考、WebRTC AEC/NS/AGC、唤醒分流及 HA 音频上传。范围为只读 review：未修改实现或设备配置，未重启服务，未播放测试音，也未采集新的同步音频样本。本文是审查结论，不是修复验收报告。

**主要结论：当前源码存在 AFE 结构性问题，不能仅按增益不足处理。** 最明确的三项是：修改版 AEC3 条件性覆盖消回声输出；播放状态切换销毁和重建 AEC；自定义残余相减没有参考延时对齐和双讲保护。参考信号的采样率转换、纯度及硬件配置一致性还需要验证。

## 1. 证据与适用范围

本文使用三种证据标记：

- **设备实测**：2026-11-17 从设备运行状态、device tree、ALSA mixer 或 HA 实体读取的结果。
- **源码确认**：当前仓库代码和本地 WebRTC 1.3 构建源码明确体现的行为。
- **待验证**：由上述事实提出的风险，需要运行库核对、寄存器或同步波形验证，不能作为已确定的根因。

设备 `10.1.0.48` 运行 `linux-voice-assistant-cpp`，但设备程序哈希与本地构建产物不同，内核构建时间也不同。设备程序 SHA-256 为：

```text
6849d88281b0ae1360733c924a0158f0abfa6c20f5ddd6e0bd3700974dd87c85
```

设备程序依赖 `libwebrtc-audio-processing-1.so.3`。后续连接设备时 SSH 不可达，因此未完成运行中 WebRTC 动态库与仓库补丁的一致性核对。本文不将源码行为无条件视为设备固件已验证行为；11 月 19 日整理文档时未重新检查设备。

整理时仓库 HEAD 为 `0af62fc84`，工作区已有未提交修改，包括采集和卫星相关文件。源码审查依据工作区内容，不是纯 HEAD 快照。

## 2. 设备运行快照

| 项目 | 2026-11-17 读取结果 |
| --- | --- |
| 主采集设备 | `hw:0,4`，由 LVA 打开 |
| 采集格式 | S16_LE、16000 Hz、4 声道 |
| ALSA period / buffer | 160 / 8000 frames，即 10 / 500 ms 的容量 |
| 实际采集状态 | RUNNING；数次读取的队列延迟为 0 或 64 frames，不能把 500 ms 容量当作实际延迟 |
| loopback 麦克风来源 | PDMIN，2 声道，mask `0x3` |
| loopback 播放参考来源 | TDMOUT_C，2 声道，mask `0x3` |
| loopback `mic-src` 属性 | 实际 device tree 中不存在 |
| PulseAudio 麦克风入口 | 另行打开 `hw:0,2`，16 kHz、2 声道，source 为 IDLE |
| PulseAudio 播放端 | 启动日志及配置为 `hw:0,1`，48 kHz、2 声道 |
| 硬件重采样控件 | `Hardware resample enable = Disable` |
| PDM | Dclk 3.072 MHz，Filter Mode 1，正常模式，非 bypass |
| PDM Gain | mixer 显示索引 14；仓库增益表对应 7 dB |
| 麦克风静音 | HA Mute=off，GPIO438=1；持久化 `mic_mute=1` 在本项目表示未静音 |
| HA Mic Auto Gain | 10 |
| HA Mic Noise Suppression | Medium，对应 2 |
| HA Mic Volume | 1600 |
| 唤醒 | Okay Nabu，阈值 0.85 |
| 语音处理后端 | Home Assistant |

上述状态能证明采集正在运行，但不能证明通道内容、信噪比、参考质量或 AEC 效果正确。

## 3. 实现链路

以下流程依据源码。主采集路径绕过 PulseAudio，直接读取 ALSA loopback。

```text
两路 PDM mic
    ↓
硬件 PDM 抽取、滤波、位宽转换
    ↓
硬件 loopback ───────────── TDMOUT_C 播放参考
    ↓                            ↓
hw:0,4：16 kHz、S16_LE、4 声道，每次读取 160 frames
    ├─ mic0 → 语音输入；mic1 未参与后续处理
    └─ ref2/ref3 取平均 → 单声道播放参考
                 ↓
WebRTC ProcessReverse(ref) → Process(mic)
    ├─ 主输出：AEC/NS 按状态启停 → 固定数字 AGC → 主路唤醒
    ├─ 导出的线性 AEC 输出 → 第二路唤醒
    └─ 主输出 → Sendspin 自定义残余相减 → Mic Volume → HA / STT
```

| 处理项 | 无播放，far-end=false | 播放状态使 far-end=true |
| --- | --- | --- |
| AEC3 | 关闭 | 开启，使用仓库定制输出逻辑 |
| WebRTC HPF | 此配置未启用；不代表底层 PDM 没有 HPF | 启用 |
| 独立 NS | 按用户设置启用 | 强制关闭 |
| AGC1 | `kFixedDigital` | `kFixedDigital` |
| 第二路唤醒 | 无线性 AEC 帧输入 | 有输入；AEC 刚开启后 1.5 秒内抑制其检测事件 |
| 自定义残余相减 | 不执行 | 仅 external far-end，即 Sendspin 活跃时执行 |

这里的 far-end 来自播放器状态，不是直接通过参考 PCM 能量判断。主路唤醒和 HA 上传使用不同的最终音频；第二路唤醒又取自 AGC 之前的线性输出。

## 4. 主要发现

优先级表示排查和设计整改顺序，不表示已经通过设备录音确认发生了同等严重的故障。

### AFE-01：AEC3 输出覆盖绕过消回声和残余抑制

**优先级：P1。证据：源码确认；设备库版本待核对。**

项目补丁在 `EchoRemoverImpl::ProcessCapture()` 开始时保存 AEC 输入，并在正常 `suppression_filter_.ApplyGain()` 完成之后覆盖输出。当前 16 kHz 单频带路径满足该补丁的条件：

1. `nearend_state=true` 时，把 AEC 输入复制回输出。这是尚未完成线性消回声的信号，可能包含用户声音和扬声器回声。
2. 否则，如果 `UseLinearFilterOutput()` 为真，直接用线性 AEC 输出覆盖，绕过刚计算的非线性残余回声抑制。
3. 其余状态保留原抑制器输出。

这不是单纯降低抑制强度。用户与音乐同时发声时，近端检测可能使主路恢复包含回声的输入；近端不存在且线性输出可用时，残余抑制又被跳过。变化作用于整个 APM 主输出，同时影响主路唤醒与 HA 识别。

补丁没有为三种输出增加延时匹配或交叉淡入淡出。原抑制器包含跨块重叠合成，直接替换存在输出连续性风险，实际接缝程度需用波形确认。

依据：[AEC3 补丁](../buildroot/package/webrtc-audio-processing/0001-aec3-improve-voice-during-playback.patch)，重点为 `capture_input` 保存与 `ApplyGain` 后覆盖部分。

### AFE-02：播放切换会丢失 AEC 收敛状态

**优先级：P1。证据：应用和本地依赖源码确认。**

`WebRtcProcessor::ReconcileGateLocked()` 根据两个 far-end 标记调用 `ApplyConfigLocked()`，改变 `echo_canceller.enabled`。WebRTC 1.3 的 `AudioProcessingImpl::ApplyConfig()` 检测到此变化后调用 `InitializeEchoController()`：关闭时 `reset()`，开启时新建 `EchoCanceller3`。

因此，未重建整个 APM 对象不等于保留 AEC 滤波器。每次实际发生关闭再开启，都需要重新收敛；持续播放且状态不变时，不会每帧重建。

现有 1.5 秒 guard 仅屏蔽第二路唤醒的检测事件，不能恢复滤波器状态，也不保护主路音频质量。NS 同样随播放状态启停，在 WebRTC 内部重新初始化。提示音、TTS、音乐启停附近的音频处理存在明显状态切换。

依据：[WebRtcProcessor.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/WebRtcProcessor.cpp) 的 `ApplyConfigLocked()` / `ReconcileGateLocked()`；本地构建源码 `output/3reality_trspk/build/webrtc-audio-processing-1.3/webrtc/modules/audio_processing/audio_processing_impl.cc` 的 `ApplyConfig()` / `InitializeEchoController()`。

[既有播放中唤醒记录](../test/test_doc/lva/PR18_WAKE_DURING_PLAYBACK.md) 中“ApplyConfig 保留 AEC3 收敛状态”的描述与依赖实现不符，不应继续作为设计依据。

### AFE-03：自定义残余相减缺少延时对齐和双讲保护

**优先级：P1。证据：源码确认；实际语音损伤待测。**

`SuppressSendspinResidual()` 每 10 ms 对 APM 输出与当前参考计算相关性，参考 RMS 和相关性达到阈值后，按限幅系数执行：

```text
输出 = APM 输出 − 系数 × 当前参考
```

该步骤没有参考延时搜索或对齐、声学路径滤波、跨帧系数平滑和双讲保护。APM 输出已经经过内部缓冲、滤波及 AGC，同一次 ALSA 读取不能保证它与未处理参考逐样本对齐。

结果可能是不能消除延迟回声，或在短时偶然相关时削弱用户语音。它只对 Sendspin 生效，且位于唤醒 tap 之后，因此不能用于解释所有来源的唤醒问题，却可能造成“已唤醒但识别音频更差”。

依据：[WebRtcProcessor.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/WebRtcProcessor.cpp) 的 `SuppressSendspinResidual()`。

### AFE-04：播放参考的速率转换、纯度和同步尚未验证

**排查优先级：P1。证据：设备配置与源码；信号是否错误待验证。**

播放端配置为 48 kHz，PDM/loopback 为 16 kHz，应用把参考声道直接作为 16 kHz 输入 AEC。设备读到硬件重采样控件关闭，仓库 loopback 驱动选择 `MIC_RATE` 输出。

这些事实不能单独证明硬件存在错误抽样；需要核实该芯片 loopback 的实际行为，不能仅凭 mixer 控件就认定没有任何内部转换。尚缺以下证据：

- 48→16 kHz 参考转换是否具有正确的抗混叠处理，是否出现频谱折叠、重复或丢样。
- mic/ref 相对延时是否稳定，长时间播放是否产生漂移。
- 参考是否只包含播放信号，是否混入近端麦克风信号。
- 对 ref2/ref3 取平均是否匹配实际扬声器声道组合，有无相消或信息损失。

`WebRtcProcessor.h` 注释把空闲参考描述为串音并据此关闭 AEC，但注释不能替代通道测量。若参考含近端语音，可能导致 AEC 把用户声音作为回声消除；目前不能宣称这一现象已实测。

`set_stream_delay_ms(0)` 本身也不能直接判错：本地 AEC3 配置仍启用内部延时估计。同一交织 buffer 只证明一起交付，既不能证明零声学延时，也不能证明 AEC 无法自行对齐。

依据：[loopback.c](../sources/kernel/sound/soc/amlogic/auge/loopback.c) 的 `loopback_set_ctrl()`、[AudioCapture.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/AudioCapture.cpp) 的 `ThreadLoopAlsa()`、[WebRtcProcessor.h](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/WebRtcProcessor.h)。

### AFE-05：两个入口共享 PDM 硬件，配置一致性存在疑点

**排查优先级：P2。证据：设备状态与源码；硬件最终状态待验证。**

PulseAudio 打开 `hw:0,2`，LVA 打开 `hw:0,4`。两条路径最终都访问 PDM；仓库中的 PDM DAI prepare 和 loopback prepare 都会配置 PDM 控制及滤波器。需要验证打开、恢复或重新准备任一入口时，是否覆盖另一入口依赖的配置。双入口存在本身不等于已发生冲突。

其中一个明确疑点是实际 device tree 缺少 `mic-src`：按仓库 `datatin_pdm_cfg()` 实现，无法关联 PDM 对象时使用 `gain_index=0`，即 0 dB，可能覆盖 mixer 显示索引 14 所代表的 7 dB。mixer getter 返回软件保存值，不足以证明硬件正在使用该值。

这是硬件配置归属问题，不能仅靠提高应用增益掩盖。由于运行内核与本地构建不同，是否确实覆盖仍需核对。

依据：[loopback.c](../sources/kernel/sound/soc/amlogic/auge/loopback.c) 的 `loopback_platform_probe()` / `datatin_pdm_cfg()`；[pdm.c](../sources/kernel/sound/soc/amlogic/auge/pdm.c) 的增益 getter/setter 和 DAI prepare；[PDM 增益表](../sources/kernel/sound/soc/amlogic/auge/pdm_hw_coeff.h)。

### AFE-06：降噪策略随状态变化，多麦能力未使用

**优先级：P2。证据：源码确认；属于策略和能力限制。**

播放状态下独立 NS 强制关闭。结合 AFE-01，部分状态下既绕过残余回声抑制，又没有独立 NS，输出噪声底和回声含量可能随状态变化。

应用虽采集两路 PDM，但固定选择 mic0，未使用 mic1 做质量选择、融合或波束形成。这限制远场能力，也无法规避某一路较弱或受结构遮挡的情况；单麦方案本身不是程序错误，是否需要多麦算法应由原始信号及目标距离决定。

“Mic Auto Gain”使用的是 `kFixedDigital`：带压缩和 limiter 的固定数字增益模式，不是持续根据远近声调整目标电平的自适应模式。两路唤醒输入所经过的处理也不同，需要分别评估，不能以其中一路表现代表整个 AFE。

依据：[AudioSetup.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/app/AudioSetup.cpp)、[AudioCapture.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/AudioCapture.cpp)、[WebRtcProcessor.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/audio/WebRtcProcessor.cpp)。

## 5. 会被感知为收音差的其他问题

### 5.1 后置放大可能使识别音频削顶

设备 Mic Volume=1600，对应 APM 之后乘 16，约 +24 dB，再直接饱和到 int16。放大前的峰值超过约 2048（−24 dBFS）就存在削顶风险。前置 WebRTC limiter 不能保护后续这一级放大。

该放大位于唤醒分流之后，因此提高此参数不会帮助唤醒。是否已产生严重削顶，要用真实语音样本测量，不能从配置直接推断。依据：`AudioCapture::PostFrame()`。

### 5.2 唤醒提示音期间的指令开头可能被丢弃

`Satellite` 先显示 Listening 并播放唤醒提示音，结束后才启动 HA 上传，且在启动上传前清空 mic ring；未上传期间主循环也会排空该 ring。

连续说“唤醒词＋指令”时，提示音期间说出的部分可能丢失。这是端到端时序问题，不是原始麦克风灵敏度问题。依据：[Satellite.cpp](../buildroot/package/thirdreality/linux-voice-assistant-cpp/src/satellite/Satellite.cpp) 的唤醒处理、`OpenStreamToHa()` 和 `PumpAudioToHa()`。

## 6. 验证顺序

以下为后续建议，尚未执行。

1. **固定版本和场景。** 核对运行程序、WebRTC 动态库、内核及 device tree；区分安静近端、仅播放、用户与播放同时发声、播放启停四类场景。
2. **验证 AEC 输入前提。** 同步保留 mic0、mic1、ref2、ref3，检查通道映射、信号纯度、位宽、频谱、相对延时和漂移。参考速率验证应包含能区分抗混叠效果的已知信号。
3. **验证各级处理的实际效果。** 对同一组输入比较原始 mic、线性 AEC 输出、APM 主输出、自定义残余相减后和最终上传 PCM。测量电平、削顶、连续性和近端语音保留程度，避免用不同次说话直接比较算法。
4. **对照 AEC 原有路径。** 在独立验证环境中比较当前输出覆盖补丁与原有 AEC3 输出；比较频繁启停和保持 AEC 状态的行为；隔离自定义残余相减的影响。这些属于后续实验，不代表已经授权修改生产设备。
5. **验证两条硬件入口。** 核对 PDM 与 loopback 的实际寄存器配置及 prepare 顺序影响，确认 mixer 读数是否反映实际硬件状态。
6. **验证用户体验。** 分别测安静/播放中的唤醒、双讲识别和连续说指令的开头保留；最后再确定增益、NS、唤醒阈值以及是否需要多麦处理。

仅播放、没有近端语音时，输入/输出回声能量比才适合用于评估 ERLE。双讲时不能把输出能量越低当作越好，否则可能把误抑制用户声音当成改进。

现有 `aec_loopback_test` 会自行打开 ALSA，需要停止 LVA，而且默认配置与生产路径不同，不能视为无侵入旁路采样或生产 AFE 的等价验证。后续设备播放测试按项目约定使用 10% 音量，除非用户明确指定其他值；静音期间不得绕过麦克风静音语义采集。

## 7. 结论边界

源码中的 AFE-01、AFE-02、AFE-03 足以支持“需要审查 AFE 设计，而非只调增益”的判断；但尚不能把它们直接当作当前设备所有收音问题的已验证根因。

如果完全没有播放时也收音很差，按当前应用逻辑 AEC 已关闭，AEC 输出补丁和 Sendspin 残余相减不是当时的直接原因。应优先检查两路原始 PDM 信号、共享硬件配置以及 NS 前后的语音变化。

后续工作的首要产物应是**版本一致性证据和同一时间轴上的分级音频**，再决定实现修改。当前没有充分证据判定麦克风硬件本身损坏或性能不合格。
