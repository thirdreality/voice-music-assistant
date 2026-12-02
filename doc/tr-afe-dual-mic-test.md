# VM 音箱双麦 AFE QA 测试与报告

使用研发交付的测试固件和指定的测试音箱。测试对比 `legacy`（单麦基线）、`delay-sum`（双麦延时求和）和 `mvdr`（双麦自适应增强）。每轮只运行一种模式，三个模式都用音箱上的本地 Whisper。最终交付**报告、逐条结果表和对应的音频证据**。

## 1. 开测前确认

1. 确认 QA 拿到的音箱已安装交付的测试固件。将 `QA_DEVICE` 设置为该音箱在 QA 网络上的实际地址，将 `QA_USER` 设置为获授权的登录用户名。用 `ssh "$QA_USER@$QA_DEVICE"` 登录，凭据通过单独渠道获取。报告记录测试日期、设备编号、说话人编号和实测固件版本。
2. 检查当前 QA 音箱的本地 Whisper 模型。如果尚未就绪，**先保持后台语音服务运行**，在 HA 确认设备在线，把 **Voice Processing** 选为 **3R Speaker**，等下载完成，再启动第 4 节的测试。若模型长时间未就绪，联系研发预置同一模型。当前 Whisper 固定识别英语，本轮用英文命令。HA 仍执行意图，所以转写与 HA 动作分别记分。
3. 确认麦克风物理静音已解除。音箱放音测试统一用 **10%** 音量。标记音箱位置、1 米和 3 米站位。每个场景的三个模式用同一台音箱、同样的站位和说话音量、同一份播放素材、同一个唤醒词及阈值。保持同一降噪档位，麦克风增益由 AFE 自动调节。
4. 在 QA 音箱的 SSH 终端执行下面的检查。记录设备元数据和启动参数显示的版本。模型校验通过、帮助列出测试参数、`/tmp` 有空间再开始。一轮 60 秒 PCM 约 13.5 MB，加上 WAV 和日志建议每轮预留 20 MB。每轮结束后按第 4 节传到电脑。确认本地副本解包完整后，可清理设备上的该轮测试目录。

```sh
jq -r '.device.firmwareVersion // "版本未记录"' /data/conf/device.json
grep -o 'firmware_version=[^ ]*' /proc/cmdline
model=/data/models/stt/ggml-tiny.en-q5_1.bin
expected_sha=6f98f0dacb0ed1ab5c1d7eed51d132ca139b5aca8c843a06926362d49e8cb0d0
if [ -s "$model" ] && [ "$(sha256sum "$model" | cut -d ' ' -f 1)" = "$expected_sha" ]; then
    echo 'Local STT model ready'
else
    echo 'Local STT model missing or SHA-256 mismatch'
fi
/usr/bin/linux-voice-assistant-cpp --help | grep -E -- 'capture-afe|afe-test-capture-dir|afe-test-capture-seconds|stt-dump-dir'
df -h /tmp
```

把说话句子、房间、位置和背景声都固定一轮。测试人声及背景素材需可在团队内共享，测试时让无关人员离开录音范围。实测音频、日志和报告按团队约定的位置交付。

## 2. 建立一次测试会话

在音箱 SSH 终端执行一次。命令复制当前偏好，在副本指定本地 STT 和 10% 音量。每个 take 都从同一份副本开始。

```sh
umask 077
qa_root=$(mktemp -d /tmp/afe-qa.XXXXXX)
jq '.voice_backend = "local" | .volume = 10' /data/conf/sound.json > "$qa_root/sound.json"
jq -e '.voice_backend == "local" and .volume == 10' "$qa_root/sound.json"
sha256sum /data/models/stt/ggml-tiny.en-q5_1.bin > "$qa_root/stt-model.sha256"
printf 'QA session directory %s\n' "$qa_root"
```

预检查输出 `true` 后记下 `qa_root`。断开重连后，在新终端把变量设置为刚才打印的实际路径。附带的 `stt-model.sha256` 用来写报告；每轮的测试偏好文件留在音箱上。

首轮用同一份偏好做三档对照。从每个 take 的 `frames.csv` 核对降噪档位并保留逐帧的唤醒和转写增益。已保存唤醒词列表为空时，固件使用默认 `Okay Nabu`。试跑时从日志或实际唤醒确认生效的模型。

## 3. 测试矩阵和轮次

### 固定命令

| 句号 | 说出的英文命令 |
| --- | --- |
| S01 | What time is it? |
| S02 | Turn on the test light. |
| S03 | Turn off the test light. |
| S04 | Is the test light on? |
| S05 | Set a timer for five minutes. |
| S06 | Cancel the timer. |

让 HA 的 `test light` 指向 QA 专用实体。每位说话人在各模式使用相同的句子顺序。试跑用 S01，正式复测轮换 S01–S06，并在 S05 后清掉测试定时器。报表记实际说出的句子。读错、被打断或漏记时，在原行标记并另跑一条。

### 顺序

1. **试跑**。每个模式先做一个 `smoke` take，安静 1 米，说一条 S01，确认有唤醒、STT 文件和录音包。试跑结果单独记。
2. **首轮对比**。建议先做下表前三个场景。每场景每模式 10 次，可由两位说话人各做 5 次。每个 take 录 1–3 句，上一句结束才开始下一句。拆成多个 take，保证所有句子在各自录音窗口内。可用 `P01: legacy → delay-sum → mvdr`、`P02: mvdr → legacy → delay-sum` 的顺序，减轻顺序影响。
3. **补充场景**。继续做外部电视、早开口和静音。用相同背景内容、方向和时长对比三档，记录实际完成次数。新加场景或自定义设置单独标记。

| 场景代号 | 怎么测 | 保持一致的条件 |
| --- | --- | --- |
| `quiet-1m` | 正对音箱站在 1 米处。说唤醒词，听完提示音再说短句。 | 距离从音箱测量，三档使用相同站位和朝向。 |
| `quiet-3m` | 到 3 米处重复正常流程。侧向另加一组时记下角度。 | 维持和 1 米组相近的自然说话音量。 |
| `soft-3m` | 在安静房间的 3 米站位，用较轻的自然声说 S01–S06。 | 旧版、新版各做一轮。同一人保持相同站位和说话力度，分别登记首词、尾词及整句结果。 |
| `music-1m` | 距音箱 1 米，使用音箱以 10% 播同一段音乐。听完提示音再说短句。 | 每个 take 先留约 3 秒安静，再开始音乐。记录播放方式、素材和片段起点。 |
| `tv-1m` | 外部电视或音箱播放固定片段，说话人在 1 米处照常测试。 | 记录外部声源的音量、距离、朝向和节目段。单独安排无人发指令的观察 take。 |
| `early-1m` | 1 米处说出唤醒词后紧接命令，记录开始说话时提示音是否已响。 | 每档重复相同的开口节奏，结果和正常提示音组分开。 |
| `wake-no-command` | 正常唤醒一次，听到提示音后停止说话，等监听退出。安静房间和持续风扇声各做一组。 | 风扇先运行至少 3 秒。确认 WAV 对应这次唤醒，记录 `decoded` 日志、任何非空转写和 HA 动作。 |
| `mute-1m` | 音箱以 10% 播音乐。拨到麦克风静音，等约 2 秒后试唤醒和停止词，再解除静音做一次正常唤醒。 | 记录拨键时刻和音乐是否持续。静音时应无唤醒或停止词动作，录音时间线应有缺口。 |

无人发指令的观察 take 使用 `tv-idle` 或 `music-idle`。给每档留相同的观察时长。只有背景在播放，人不说唤醒词和命令。一次误唤醒记录一次事件，保留对应日志时刻。报告给出**次数和实际观察分钟数**。

比较识别版本时，每个固件各建一个测试会话。分别保留 `trials.csv`、汇总和原始录音，并在两个报告里写明各自的固件版本与实测 AFE 模式。

## 4. 跑一轮 take

### A 终端启动录音和本地 STT

把下面四个变量改成本轮值。每次用新的 `run_id`，例如 `R001-smoke-legacy-P01`。在同一个 `qa_root` 目录下，每轮目录名唯一。用研发给定的参考通道时，三档都用同一组 `--capture-ref-channels`，并在报告记录。默认命令用固件自己的通道映射。

```sh
mode=legacy
scenario=smoke
speaker_id=P01
run_id=R001-smoke-legacy-P01

take="$qa_root/$run_id"
mkdir -m 700 "$take" &&
cp "$qa_root/sound.json" "$take/sound.json" &&
printf 'take=%s\nmode=%s\nscenario=%s\nspeaker_id=%s\n' \
    "$run_id" "$mode" "$scenario" "$speaker_id" > "$take/take-info.txt" &&
printf 'device_unix_s\ttrial\tevent\n' > "$take/events.tsv" &&
name=$(jq -r '.device.name // "thirdreality-speaker"' /data/conf/device.json) &&
/etc/init.d/S99ha-speaker voice-assistant stop &&
printf 'QA take directory %s\n' "$take" &&
/usr/bin/linux-voice-assistant-cpp --name "$name" \
    --preferences-file "$take/sound.json" \
    --voice-backend local --stt-threads 4 --capture-afe "$mode" \
    --afe-test-capture-dir "$take/capture" --afe-test-capture-seconds 60 \
    --stt-dump-dir "$take/stt" 2>"$take/lva.log"
```

这条命令以前台运行，保持 A 终端打开。录音从 ALSA 开始采集时计时，一轮最多 60 秒。关机或掉线可能中断写包；正常结束用下面的步骤。

### B 终端看日志和标记时刻

打开第二个 SSH 终端，把 `take` 设为 A 终端刚打印的完整路径。在 B 终端定义标记函数。日志用 `tail -f` 跟踪时，可开第三终端执行标记，或用 `grep` 查看当前为止的进度。

```sh
take='/tmp/afe-qa.实际路径/R001-smoke-legacy-P01'
mark() {
    printf '%s\t%s\t%s\n' "$(date +%s)" "$1" "$2" >> "$take/events.tsv"
}
grep -E 'capture backend=|voice backend=local|model loaded|recording [0-9]+ s|take saved' "$take/lva.log"
```

开始说话前确认 `capture backend=alsa afe=本轮模式`、`voice backend=local`、`[local-stt] model loaded`、`[afe-test] recording ...` 都出现。确认麦克风已解除静音且扬声器音量为 10%。若模式或本地 STT 不符，结束本轮并另起新 take。每个 take 稳定约 3 秒后开始测。

### 逐句操作

1. 给本轮第一条取试次号 `T01`，后续依次为 `T02`、`T03`。在 B 终端执行 `mark T01 wake_start` 后，说一次设备当前配置的唤醒词。记录有没有播放提示音或亮起监听灯。
2. 正常场景在提示音结束后说指定命令。能及时标记时执行 `mark T01 command_start`。早开口组由人连续说唤醒词和命令，标记由另一人或 AI 同步记；可在备注写大致节奏。
3. 听到回复或确认本轮已结束后执行 `mark T01 trial_end`。查以下信号并记进表格。漏唤醒也保留这一行。等设备恢复空闲再做下一句，避免把唤醒冷却或上一轮的回复串进结果。
4. 无人指令场景用 `mark OBS01 observation_start` 和 `mark OBS01 observation_end`。静音场景可用 `mark M01 mute_on`、`mark M01 mute_off`，并记音乐是否继续。观察区间内的 `starting voice pipeline` 可作为误唤醒证据。

```sh
grep -nE 'starting voice pipeline|local STT listening|final \(|heard nothing|decoded |take saved|could not save' "$take/lva.log"
```

- **唤醒**用提示音、监听灯和 `starting voice pipeline` 核对。不要把反复出现的模型候选日志当成多次实际唤醒。
- **识别**用 `stt/utterances.jsonl` 的 `text` 判分，并记录同一行的 `wav`。用 `events.tsv`、日志和 `started_unix_ms` 对上本次 `Txx`。新版会收录提示音结束前最多 550 ms 的音频，所以 WAV 起点可能早于 `local STT listening` 日志。每个 WAV 对应一个本地 STT 结果。漏唤醒、超时或误触发会使序号和试次号不同。
- **首词**比较期望词、转写文本和对应 WAV。WAV 已有首词但转写漏掉，记为转写漏词。WAV 听不到首词时，核听 `speech.pcm` 对应附近的音频，再给出判断。时间线上的 PCM 对应采集帧，AFE 有自身处理延迟。证据不足就标记不确定。
- **HA 动作**按测试灯、回复或 HA 界面单独记。HA 动作失败时，仍按实际转写给 STT 记分。

### 结束、检查和取回

最后一条有结果后等日志出现 `take saved`，在 A 终端按 Ctrl+C。录音窗口内提前 Ctrl+C 也会保存已采集的帧，此时在报告记结尾时间和实际时长。等待进程退出后核对文件并记下完整路径。没有 `manifest.json` 的轮次先查 `lva.log` 和空间，标记录音不完整。

```sh
test -s "$take/capture/manifest.json" &&
ls -l "$take/capture" "$take/stt" &&
printf 'QA take directory %s\n' "$take"
```

在 QA 电脑的终端取回本轮文件。音箱使用 BusyBox `tar`，通过 SSH 将未压缩归档直接写到电脑。把 `QA_USER`、`QA_DEVICE`、`QA_TAKE_PATH` 和 `take_id` 替换成本轮实际值。SSH 提示输入密码时使用单独收到的凭据。

```sh
QA_USER='替换为 QA 音箱的 SSH 用户名'
QA_DEVICE='替换为 QA 音箱在当地网络的实际地址'
QA_TAKE_PATH='/tmp/afe-qa.实际路径/R001-smoke-legacy-P01'
report_dir="$PWD/afe-qa-report"
archive_dir="$PWD/afe-qa-archives"
take_id='R001-smoke-legacy-P01'
archive="$archive_dir/$take_id.tar"
take_dir="$report_dir/takes/$take_id"
mkdir -p "$report_dir/takes/$take_id" "$archive_dir"
ssh -T "$QA_USER@$QA_DEVICE" \
    "tar -C '$QA_TAKE_PATH' -cf - capture stt lva.log events.tsv take-info.txt" > "$archive.part" &&
tar -tf "$archive.part" > /dev/null &&
mv "$archive.part" "$archive" &&
tar -xf "$archive" -C "$take_dir" &&
test -s "$take_dir/capture/manifest.json" &&
printf 'QA take extracted to %s\n' "$take_dir"
```

下一轮回到步骤 4A，换 `run_id` 和相应模式。全部做完后确认 A 终端测试实例已退出，再在音箱恢复后台服务。检查 HA 设备重新在线。

```sh
/etc/init.d/S99ha-speaker voice-assistant start
```

### 常见中断怎么记

| 看到的情况 | 当轮怎么处理 |
| --- | --- |
| 找不到本地模型，或日志显示 `voice backend=ha` | 先结束本轮，恢复后台服务，在 HA 确认选择了 3R Speaker，等模型校验通过再重跑。如果 `--stt-dump-dir` 报必须启用本地模式或安装模型，按同样步骤处理。 |
| 采集启动失败或提示目录已存在 | 查 `lva.log`。确认原后台语音服务已停止，重跑使用新的 `run_id`。保留原轮次日志。 |
| 录音窗口结束前来不及说完 | 结束当前 take。已完成且有证据的试次仍可用。超窗条目标注缺连续 PCM，用新 take 补测。 |
| 没有 `manifest.json` | 等测试进程有序退出，查日志和空间。保留已生成的文件，报告中标记该 take 不完整。 |
| 已唤醒，转写有结果，HA 没执行 | 记录实际转写和 HA 动作失败。查看 HA 是否在线、测试实体名称是否匹配后，再决定要不要补一次动作验证。 |

如果当轮录音不完整，仍从 QA 电脑取回现有证据。先设置与上面相同的变量，然后执行下面的命令。保留对应的 `takes/<take_id>/`，在报告标为不完整。

```sh
incomplete="$archive_dir/$take_id.incomplete.tar"
mkdir -p "$take_dir" "$archive_dir" &&
ssh -T "$QA_USER@$QA_DEVICE" "cd '$QA_TAKE_PATH' && sh -s" > "$incomplete.part" <<'REMOTE' &&
set --
for item in capture stt lva.log events.tsv take-info.txt; do
    if [ -e "$item" ]; then set -- "$@" "$item"; fi
done
if [ "$#" -eq 0 ]; then exit 1; fi
tar -cf - "$@"
REMOTE
tar -tf "$incomplete.part" > /dev/null &&
mv "$incomplete.part" "$incomplete" &&
tar -xf "$incomplete" -C "$take_dir"
```

## 5. 生成 QA 提交报告

### 核对每个 take 的原始文件

| 文件 | QA 怎么用 |
| --- | --- |
| `take-info.txt`、`events.tsv` | 确认测试轮、模式、场景、说话人和每个试次的设备 Unix 秒。 |
| `lva.log` | 核对模式和本地 STT 启动，按行号引用唤醒、开始监听和转写结果。 |
| `capture/manifest.json` | 确认写包完成。模式应与 `take-info.txt` 一致。记下 `captured_frames`、`requested_seconds`、`started_unix_ms` 和参考通道。自动增益固件使用 `schema: 2`，并记录 `gain_control: automatic`。 |
| `capture/raw.pcm` | 16 kHz、S16_LE 四路交错，槽 0/1 为麦，槽 2/3 为扬声器回采。保留原文件，供研发在同一录音上重跑不同 AFE。 |
| `capture/wake.pcm`、`capture/speech.pcm` | 16 kHz、S16_LE 单声道。分别保存唤醒主路及送到识别侧前的连续音频。 |
| `capture/secondary.pcm` | 双麦档为保底麦，`legacy` 为线性 AEC 唤醒支路。支路数据无效的帧填零，以 CSV 为准。 |
| `capture/frames.csv` | 时间、采集断点、有效支路、播放与空间处理状态、降噪档位。版本 2 的 `wake_gain` 和 `speech_gain` 是应用限幅后的帧末增益倍数，`1.0` 表示原幅度。版本 1 记录旧固件的手动设置。值为 `-1` 的状态表示该模式未记录此项。出现 `gap_before=1` 时用实际时间戳对齐后续帧。 |
| `stt/utterance-*.wav`、`stt/utterances.jsonl` | 每条实际送本地 STT 的 16 kHz 单声道音频与转写。整段录音到时后逐句 STT 仍可继续，超出录音窗的句子单独注明。没有成功完成本地 STT 时，文件可以为空。 |

单个完整帧有 160 个采样点。用 `captured_frames` 校验文件字节数，`raw.pcm` 应为帧数 × 1280，其余三份单声道 PCM 各为帧数 × 320，`frames.csv` 的数据行数应为帧数。首词疑似丢失时保留整个 take，便于研发查看唤醒、提示音和命令之间的时间线。

复听先打开逐句 WAV。核听 `speech.pcm` 时，用音频编辑器的原始音频导入功能，选择有符号 16 位 PCM、小端、16 kHz、单声道，偏移 0。导入 `raw.pcm` 时选四声道，导入后的第 1、2 路是两颗麦。用 `frames.csv` 的 `elapsed_ms` 找到事件附近的帧，再按帧号定位导入音频。录音有缺口时，实际经过时间和音频文件中的时间会不同。

### 先做逐条表，再做汇总

在 QA 电脑的 `afe-qa-report/` 中创建 `trials.csv`。每次主动说唤醒词填一行，漏唤醒也填。试跑和静音门控测试可以一起记，保留各自的场景代号。

```csv
take,trial,mode,scenario,speaker_id,distance_m,position,prompt_id,expected_text,valid,wake,stt,actual_text,first_word,stt_ms,ha_action,stt_wav,evidence,notes
```

| 字段 | 怎么填 |
| --- | --- |
| `valid` | 正常完成的尝试填 `1`。说错、被打断、模式不符或漏记导致无法使用的尝试填 `0`，说明原因。设备未识别或未唤醒属于有效的失败结果。 |
| `wake` | `hit`、`miss` 或 `unknown`。 |
| `stt` | `correct`、`wrong`、`empty`（确认空转写）、`no_result`（唤醒后没有结果）、`na`（未唤醒）、`unknown`（证据不全）。整句仅忽略大小写和标点，保留词的增、删、错。 |
| `first_word` | `ok`、`missing`、`wrong`、`na` 或 `unknown`。无可核对的转写和音频时用 `na` 或 `unknown`，并说明原因。是否在 WAV 中听得到原词写到 `notes`，区分音频缺失与转写错误。 |
| `stt_ms` | 有匹配的 JSONL 记录时填 `final_unix_ms - started_unix_ms`，否则留空。这个数含等待说话、VAD 和识别时间。若另外报 Whisper 解码耗时，用 `decoded ... in ... ms` 日志的数值并单独标注。 |
| `ha_action` | `ok`、`failed`、`na` 或 `unknown`。 |
| `stt_wav`、`evidence` | WAV 用 take 内相对路径，例如 `stt/utterance-2.wav`。证据可写 `lva.log:87`、`events.tsv:T02`、`capture/speech.pcm @ 21.2s`。缺证据给出原因。 |

无人发指令的观察另记 `background.csv`，每个有效观察区间一行。误唤醒有多个时，在证据栏按时间列出。

```csv
take,mode,scenario,observation_s,false_wakes,evidence,notes
```

以「场景 + 模式」分组，排除 `valid=0`。核心统计是尝试数、唤醒命中数、整句正确数、可判首词数及其中首词缺失数。把唤醒未知、无 STT 结果和证据缺失的数量列出来，避免把未知当成确认失败。只比较同一个场景的三个模式。误唤醒汇总按背景场景报告总次数和实际观察时长，短时观察可标为初测。

### 可选的一键汇总

下面命令在 QA 电脑的 `afe-qa-report/` 目录执行。它从填写好的 CSV 生成 `summary.md`，并校验引用到的 take 的模式和 PCM 长度。对试次的判分来自 `trials.csv`，脚本适合交给 AI 执行。

```sh
python3 - <<'PY'
import csv
import json
from collections import defaultdict
from pathlib import Path

def rows(path):
    with path.open(encoding="utf-8-sig", newline="") as file:
        return list(csv.DictReader(file))

trials = rows(Path("trials.csv"))
background_path = Path("background.csv")
background = rows(background_path) if background_path.exists() else []
groups, background_groups, warnings = defaultdict(list), defaultdict(list), []
expected_modes = {}
for row in trials + background:
    old = expected_modes.setdefault(row["take"], row["mode"])
    if old != row["mode"]:
        warnings.append(f'{row["take"]} 在表格中出现了多个模式')
if not expected_modes:
    warnings.append("表格暂无测试记录")

for take, mode in sorted(expected_modes.items()):
    capture = Path("takes") / take / "capture"
    try:
        manifest = json.loads((capture / "manifest.json").read_text(encoding="utf-8"))
        count = manifest["captured_frames"]
        if manifest["mode"] != mode or not isinstance(count, int) or count <= 0:
            raise ValueError("模式不符或录音帧数为零")
        for name, width in (("raw.pcm", 1280), ("wake.pcm", 320),
                            ("speech.pcm", 320), ("secondary.pcm", 320)):
            if (capture / name).stat().st_size != count * width:
                warnings.append(f"{take}/{name} 长度与清单不符")
        if len(rows(capture / "frames.csv")) != count:
            warnings.append(f"{take}/frames.csv 行数与清单不符")
    except (OSError, ValueError, KeyError) as error:
        warnings.append(f"{take} 无法校验录音包：{error}")

for row in trials:
    groups[row["scenario"], row["mode"]].append(row)
for row in background:
    background_groups[row["scenario"], row["mode"]].append(row)

lines = [
    "# QA 汇总", "",
    "| 场景 | 模式 | 有效尝试 | 唤醒命中 | 唤醒未知 | 整句正确 | 已唤醒未出结果 | STT 未知 | 首词缺失 / 可判 | 排除 |",
    "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
]
for (scenario, mode), group in sorted(groups.items()):
    valid = [r for r in group if r["valid"] == "1"]
    hits = sum(r["wake"] == "hit" for r in valid)
    wake_unknown = sum(r["wake"] == "unknown" for r in valid)
    correct = sum(r["stt"] == "correct" for r in valid)
    no_result = sum(r["wake"] == "hit" and r["stt"] == "no_result" for r in valid)
    stt_unknown = sum(r["stt"] == "unknown" for r in valid)
    missing = sum(r["first_word"] == "missing" for r in valid)
    known = sum(r["first_word"] in ("ok", "missing", "wrong") for r in valid)
    lines.append(
        f"| {scenario} | {mode} | {len(valid)} | {hits} | {wake_unknown} | "
        f"{correct} | {no_result} | {stt_unknown} | {missing} / {known} | {len(group) - len(valid)} |"
    )

lines.extend(["", "## 无人发指令的背景观察", ""])
for (scenario, mode), group in sorted(background_groups.items()):
    seconds = sum(float(r["observation_s"]) for r in group)
    count = sum(int(r["false_wakes"]) for r in group)
    lines.append(f"- {scenario} / {mode}，观察 {seconds:g} 秒，误唤醒 {count} 次。")
if not background_groups:
    lines.append("本次没有背景观察记录。")

lines.extend(["", "## 录音包校验", ""])
lines.extend(f"- {warning}" for warning in warnings)
if not warnings:
    lines.append("已校验表格引用 take 的录音模式、帧数和文件长度。")

Path("summary.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
print("已生成 summary.md")
PY
```

### 提交包

创建 `report.md`，写设备、固件版本、模型及哈希、唤醒词、STT 线程数、麦克风设置、测试房间、测试日期、背景素材和音箱音量。引用 `summary.md` 或把汇总表粘贴进报告。再写以下内容。

1. **结果**。逐场景给出三个模式的有效次数、唤醒和转写结果。说明哪种模式在什么场景领先，注明有多少条证据或测试未完成。
2. **典型问题**。每类问题给出至少一个可复听的例子，写明 `take + Txx + 时间或日志行号 + WAV 路径`。优先写远讲漏唤醒、播放时插话失败、首词缺失和误唤醒。
3. **例外和复测**。列出未完成场景、设备故障、超窗、证据缺失以及主动判无效的轮次，附复测对应的 take。保留原失败数据。
4. **附件**。交付 `report.md`、`trials.csv`、`background.csv`（如有）、`summary.md`（如生成）和 `takes/`。设备上复制的 `sound.json`、登录凭据和不相关录音留在测试环境。

报告可以按下面的模板填。

```markdown
# VM 音箱双麦 AFE QA 报告

- 日期 / QA / 设备编号 / 固件版本
- STT 模型 / SHA-256 / 线程数 / 唤醒词及阈值
- 麦克风设置 / 回采通道 / 扬声器音量
- 房间 / 说话人 / 站位 / 播放素材和起点

## 实测范围和结果
填写实际覆盖的场景和次数，附汇总表或链接到 summary.md。

## 可复现问题
每条填写场景、模式、设备表现、期望与实际转写、take、试次、时间和证据路径。

## 缺失、异常和复测
填写未测项、证据不足项、被排除试次的理由及复测 take。

## 附件
列出逐条表、背景观察表和录音包目录。
```

在 QA 电脑上回到 `afe-qa-report/` 的上一级目录，执行下面的命令。打包前确认交付目录内只含报告、表格和 QA 数据。从设备取回的压缩包已保存在 `afe-qa-archives/`，交付目录中保留解包后的原始文件。

```sh
tar -czf afe-qa-report.tar.gz afe-qa-report/
tar -tzf afe-qa-report.tar.gz | head -30
```

## 6. 用 AI 辅助跑流程

QA 负责确认固件版本、摆位、调到 10%、说话和操作物理静音。AI 可以用已授权的 SSH 会话执行设备命令、等待采集和 STT 就绪、记录日志、核对文件、生成和打包报告。每轮 AI 报出 `take` 和试次号，等 QA 确认已开口或已完成后再记下一条。拿不准是否真的发声、是否听到提示音或音频中有没有首词，就向 QA 确认并把未确认项留在表里。

可把下面这段和本文件一起交给测试助手填写执行。

> 我提供了已安装测试固件的 QA 音箱。请按本手册跑双麦 AFE 对比。先确认设备、固件版本、当前模式、测试句子和音箱 10% 音量。使用本地 STT，先跑试测，确认采集和逐句文件可用。每轮只测一个模式，提示我说指定句子并给出试次号。记录实际唤醒、转写、首词、HA 动作和时间戳。只通过已授权方式连接，报告不包含登录凭据。遇到文件缺失、断点或对不上试次时保留证据和原始行，向我核对或标未知。最后把 `report.md`、两份 CSV、汇总和各轮原始音频及日志一起打包，告诉我哪些场景实测了、哪些还缺数据，然后恢复音箱后台服务。
