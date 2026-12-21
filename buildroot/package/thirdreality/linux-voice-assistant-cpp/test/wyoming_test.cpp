#include "app/CliOptions.h"
#include "audio/SpeechEngineManager.h"
#include "audio/ExternalSpeech.h"
#include "audio/WhisperTranscript.h"
#include "wyoming/Protocol.h"

#include <getopt.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

bool Parse(std::vector<std::string> args, lva::app::CliOptions& cli) {
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    optind = 0;
    return lva::app::ParseCli(static_cast<int>(args.size()), argv.data(), cli);
}

void TestLocalWake() {
    using namespace lva::audio;
    using namespace external_speech;
    WakePrefix wake;
    std::vector<std::int16_t> pcm(3 * kSampleRate, 20);
    auto fill = [&](int start, int count, int level) {
        std::fill_n(pcm.begin() + start * kFrame, count * kFrame, level);
    };
    fill(0, 20, 800);
    fill(20, 20, 120);
    pcm.front() = -800;
    fill(130, 70, 500);
    auto skip = [&] { return AfterWake(pcm, wake.Take(pcm)); };
    Check(!skip(), "unrelated request trimmed");
    wake.Remember(pcm, 400);
    ++pcm.front();
    Check(!skip(), "changed prefix matched");
    --pcm.front();
    Check(skip() == 50 * kFrame, "separated wake retained");
    Check(!skip(), "wake fingerprint reused");
    for (int t : {40, 65, 115}) {
        fill(t, 10, 150);
        wake.Remember(pcm, 400);
        Check(!skip(), "joined or early speech trimmed");
        fill(t, 10, 20);
    }
    fill(43, 10, 70);
    wake.Remember(pcm, 400);
    Check(!skip(), "soft command after wake lost");
    fill(43, 10, 20);
    auto quiet = pcm;
    std::fill_n(quiet.begin(), 40 * kFrame, 20);
    Check(AfterWake(quiet, 14) == 0, "quiet prefix changed decoder timing");
    fill(18, 6, 20);
    wake.Remember(pcm, 400);
    Check(!skip(), "second onset in wake history lost");
    fill(0, 40, 0);
    wake.Remember(pcm, 400);
    Check(!skip(), "silent prefix matched");
}

void TestTruncatedLoops() {
    using lva::audio::whisper_text::CollapseRepeats;
    using lva::audio::whisper_text::RepeatContext;
    using lva::audio::whisper_text::RepeatedTail;
    constexpr RepeatContext single{.single_segment = true};
    constexpr RepeatContext limited{.single_segment = true, .at_limit = true};
    const std::string phrase = "Tell me the weather.";
    const auto twice = phrase + " " + phrase + " ";
    Check(CollapseRepeats(twice + "Tell", single) == phrase,
          "one word of a third sentence left in the transcript");
    const auto fragment = twice + "Tell me the wea";
    Check(CollapseRepeats(fragment, limited) == phrase,
          "token limit cut off a repeated word");
    Check(CollapseRepeats(fragment, single) == fragment,
          "treated a different last word as a truncated token");
    Check(CollapseRepeats(fragment, {.at_limit = true}) == fragment,
          "changed a multi-segment transcript");
    for (const std::string tail : {"Stop", "Tell me the time", "Tell me the wea.", "Tell me 2"}) {
        Check(CollapseRepeats(twice + tail, limited) == twice + tail,
              "dropped a different continuation");
    }
    const std::string digits = "1 2 3 4. 1 2 3 4. 1";
    Check(CollapseRepeats(digits, limited) == digits, "collapsed a sequence of digits");
    const std::string correction = "Set a timer for 15. Set a timer for 15. Set a timer for 1";
    Check(CollapseRepeats(correction, limited) == correction, "changed a numeric correction");
    Check(CollapseRepeats("No... No.", {.single_segment = true, .short_reply = true}) == "No",
          "lost short reply handling");

    const std::string looped = "Can we hear the song again? We hear the song again";
    Check(RepeatedTail(looped, 1500), "missed a loop with an inconsistent first clause");
    Check(!RepeatedTail(looped, 2200), "ordinary speech rate requested a retry");
    Check(!RepeatedTail(looped + " tomorrow", 1500), "ignored a new continuation");
    Check(!RepeatedTail("Play song 1 now. Play song 1 now", 1000), "retried a number");
    Check(!RepeatedTail("Light on, light on", 500), "retried an ordinary repeat");
    Check(!RepeatedTail("Make it blue then make it blue over there", 1200),
          "treated a repeated prefix as a stuck decoder");
    Check(RepeatedTail("And then go, go, go, go, go, go, go", 1100), "missed a stuck word");
    Check(!RepeatedTail("And then go, go, go, go, go, go", 1100), "short run triggered retry");

    using namespace lva::audio::external_speech;
    std::vector<std::int16_t> pcm(kSampleRate);
    const auto fill = [&](int begin, int end, int sample) {
        std::fill(pcm.begin() + begin * kFrame, pcm.begin() + end * kFrame, sample);
    };
    Check(!SingleBurst(pcm) && !SingleBurst({}), "silence classified as one word");
    fill(15, 48, 1500);
    Check(SingleBurst(pcm), "a single reply was split");
    RepeatContext loop{.single_segment = true, .at_limit = true, .short_reply = true,
                       .single_burst = SingleBurst(pcm)};
    const std::string word = "Next, next, next, next, next, next, next, next,";
    Check(CollapseRepeats(word, loop) == "Next", "one-word loop returned two copies");
    Check(CollapseRepeats("Next, next", loop) == "Next, next", "changed an intentional repeat");
    Check(CollapseRepeats("Next next next next next now", loop) == "Next next next next next now",
          "changed a correction");
    loop.at_limit = false;
    const std::string stopped = "Sorry... Sorry... Sorry...";
    Check(CollapseRepeats(stopped, loop) == stopped, "unconfirmed loop lost words");
    loop.loop_stopped = true;
    Check(CollapseRepeats(stopped, loop) == "Sorry", "forced end still returned three copies");
    Check(CollapseRepeats("15. 15. 15.", loop) == "15. 15. 15.", "lost spoken numbers");
    loop.short_reply = false;
    Check(CollapseRepeats(stopped, loop) == stopped, "changed long speech");
    fill(55, 78, 460);
    loop.short_reply = true;
    loop.single_burst = SingleBurst(pcm);
    Check(!loop.single_burst && CollapseRepeats(stopped, loop) == stopped,
          "lost a quieter repeated word");
    fill(48, 55, 350);
    Check(SingleBurst(pcm), "shallow modulation split a reply");
    pcm.assign(160 * kFrame, 70);
    fill(30, 68, 1200);
    Check(SingleBurst(pcm), "low-level tail hid a single short word");
    fill(68, 130, 1200);
    Check(SingleBurst(pcm), "moving windows included padding in the word duration");
    fill(130, 131, 1200);
    Check(!SingleBurst(pcm), "classified sustained speech as a short word");
    fill(68, 143, 70);
    fill(125, 152, 320);
    Check(!SingleBurst(pcm), "lost a later reply in the gain recovery tail");
}

void TestJoinedWake() {
    using namespace lva::audio;
    using namespace external_speech;
    std::vector<std::int16_t> pcm(2 * kSampleRate, 10);
    auto fill = [&](int start, int count, int level) {
        std::fill_n(pcm.begin() + start * kFrame, count * kFrame, level);
    };
    fill(0, 30, 1200);
    pcm.front() = -1200;
    fill(30, 10, 50);
    fill(40, 55, 600);
    const auto original = pcm;

    WakePrefix wake;
    std::vector<std::int16_t> sent;
    for (auto sample : pcm) {
        sent.push_back(sample);
        sent.push_back(0);
    }
    bool matched = true;
    wake.Remember(pcm, 400);
    wake.Append(sent);
    ++pcm[10 * kFrame];
    Check(wake.Take(pcm, nullptr, &matched) == 40 && !matched,
          "a matching hash alone authorized wake attenuation");
    pcm = original;
    wake.Remember(pcm, 400);
    wake.Append(sent);
    const auto marker = wake.Take(pcm, nullptr, &matched);
    Check(matched && SoftenJoinedWake(pcm, marker), "joined command required a raw mic");
    Check(pcm.size() == original.size() && pcm.front() == -36 && pcm[25 * kFrame] == 400 &&
          std::equal(pcm.begin() + 35 * kFrame, pcm.end(), original.begin() + 35 * kFrame),
          "joined fade changed the command boundary");
    Check(!wake.Take(original, nullptr, &matched) && !matched, "reused local wake match");

    pcm = original;
    Check(!SoftenJoinedWake(pcm, 0) && !SoftenJoinedWake(pcm, 12) && pcm == original,
          "missing or short wake prefix changed audio");
    fill(20, 5, 20);
    Check(!SoftenJoinedWake(pcm, 40), "second onset inside the pre-roll attenuated");
    pcm = original;
    fill(35, 5, 1000);
    Check(!SoftenJoinedWake(pcm, 40), "continuous speech attenuated");
    pcm = original;
    fill(95, 60, 600);
    const auto longer = pcm;
    fill(30, 5, 180);
    const auto raised = pcm;
    Check(SoftenJoinedWake(pcm, 40) &&
          std::equal(pcm.begin() + 31 * kFrame, pcm.end(), raised.begin() + 31 * kFrame),
          "raised noise floor retained wake or changed early speech");
    pcm = raised;
    fill(30, 1, 280);
    fill(33, 7, 800);
    const auto uneven = pcm;
    Check(SoftenJoinedWake(pcm, 40) &&
          std::equal(pcm.begin() + 31 * kFrame, pcm.end(), uneven.begin() + 31 * kFrame),
          "one elevated frame hid an otherwise quiet gap");
    pcm = uneven;
    fill(30, 1, 310);
    Check(!SoftenJoinedWake(pcm, 40), "accepted a peak above the gap ceiling");
    pcm = raised;
    fill(30, 3, 60);
    fill(33, 7, 800);
    const auto before_marker = pcm;
    Check(SoftenJoinedWake(pcm, 40) &&
          std::equal(pcm.begin() + 31 * kFrame, pcm.end(), before_marker.begin() + 31 * kFrame),
          "late command onset changed after a 30 ms gap");
    pcm = before_marker;
    fill(32, 1, 800);
    Check(!SoftenJoinedWake(pcm, 40), "20 ms gap treated as a separate word");
    pcm = before_marker;
    fill(29, 1, 60);
    Check(SoftenJoinedWake(pcm, 40) &&
          std::equal(pcm.begin() + 33 * kFrame, pcm.end(), before_marker.begin() + 33 * kFrame),
          "early onset after a quiet gap lost");
    pcm = before_marker;
    fill(0, 29, 400);
    fill(29, 4, 90);
    fill(33, 1, 280);
    fill(34, 5, 50);
    Check(!SoftenJoinedWake(pcm, 40), "searched past a quiet new onset");
    pcm = raised;
    fill(30, 4, 540);
    fill(34, 5, 140);
    fill(39, 1, 680);
    const auto late_gap = pcm;
    Check(SoftenJoinedWake(pcm, 40) &&
          std::all_of(pcm.begin(), pcm.begin() + 34 * kFrame, [](auto x) { return x == 0; }) &&
          std::equal(pcm.begin() + 35 * kFrame, pcm.end(), late_gap.begin() + 35 * kFrame),
          "missed a late valley or changed the following onset");
    pcm = late_gap;
    fill(30, 1, 1000);
    Check(!SoftenJoinedWake(pcm, 40), "moved past a loud onset to reach a later valley");
    pcm = late_gap;
    fill(40, 45, 20);
    Check(SoftenJoinedWake(pcm, 40), "missed speech after a short pause");
    pcm = late_gap;
    fill(40, 60, 20);
    Check(!SoftenJoinedWake(pcm, 40), "unrelated late speech relaxed the wake guard");
    pcm = raised;
    fill(120, 40, 10);
    fill(160, 20, 500);
    Check(!SoftenJoinedWake(pcm, 40), "unverified tail relaxed wake guard");
    pcm = raised;
    fill(120, 40, 10);
    fill(120, 5, 500);
    Check(!SoftenJoinedWake(pcm, 40), "brief noise relaxed wake guard");
    pcm = raised;
    fill(30, 5, 250);
    Check(!SoftenJoinedWake(pcm, 40), "shallow valley attenuated speech");
    pcm = longer;
    fill(30, 5, 350);
    const auto overlap = pcm;
    Check(!SoftenJoinedWake(pcm, 40) && pcm == overlap, "continuous long command attenuated");

    pcm = longer;
    fill(30, 10, 700);
    const auto through_marker = pcm;
    Check(!SoftenJoinedWake(pcm, 40) && pcm == through_marker,
          "loud continuous speech mistaken for a late wake");
    fill(40, 2, 60);
    Check(!SoftenJoinedWake(pcm, 40), "brief post-marker dip changed the prefix");
    fill(42, 1, 60);
    const auto late = pcm;
    Check(SoftenJoinedWake(pcm, 40) && pcm.size() == late.size() &&
          pcm.front() == 0 && pcm[18 * kFrame] == 600 &&
          std::equal(pcm.begin() + 20 * kFrame, pcm.end(), late.begin() + 20 * kFrame),
          "late wake changed the last 200 ms of pre-roll");
    pcm = late;
    fill(35, 1, 250);
    Check(!SoftenJoinedWake(pcm, 40), "unsteady tail enabled late wake treatment");
    pcm = late;
    fill(20, 5, 20);
    Check(!SoftenJoinedWake(pcm, 40), "late gap hid an earlier command onset");
    pcm = through_marker;
    fill(46, 54, 10);
    Check(!SoftenJoinedWake(pcm, 40), "late wake lacked a second onset");
    pcm = through_marker;
    fill(50, 3, 60);
    Check(!SoftenJoinedWake(pcm, 40), "late gap search extended into the command");

    pcm = longer;
    fill(35, 5, 700);
    const auto early = pcm;
    Check(SoftenJoinedWake(pcm, 40) && pcm.size() == early.size() &&
          std::all_of(pcm.begin(), pcm.begin() + 30 * kFrame, [](auto x) { return x == 0; }) &&
          std::equal(pcm.begin() + 31 * kFrame, pcm.end(), early.begin() + 31 * kFrame),
          "separated wake changed an early command");
    pcm = longer;
    fill(20, 5, 20);
    Check(!SoftenJoinedWake(pcm, 40), "early second onset lost from long request");
    pcm = longer;
    pcm.resize(5 * kSampleRate + 1);
    Check(!SoftenJoinedWake(pcm, 40), "wake treatment exceeded the paired buffer");
    pcm = original;
    fill(40, 55, 10);
    Check(!SoftenJoinedWake(pcm, 40), "isolated wake treated as joined speech");

    pcm.resize(120 * kFrame);
    const auto isolated = pcm;
    Check(SoftenJoinedWake(pcm, 40) && pcm.front() == 0 && pcm[25 * kFrame] == 600 &&
          std::equal(pcm.begin() + 27 * kFrame, pcm.end(), isolated.begin() + 27 * kFrame),
          "isolated wake changed samples near or after the marker");
    pcm = isolated;
    pcm.pop_back();
    Check(!SoftenJoinedWake(pcm, 40), "incomplete quiet tail enabled isolated wake treatment");
    pcm = isolated;
    fill(17, 5, 25);
    Check(!SoftenJoinedWake(pcm, 40), "isolated wake removed an early reply");
    pcm = isolated;
    fill(0, 30, 240);
    fill(35, 5, 10);
    fill(118, 2, 52);
    Check(!SoftenJoinedWake(pcm, 40), "ignored speech relative to a quiet wake");
    pcm = isolated;
    fill(37, 3, 95);
    Check(!SoftenJoinedWake(pcm, 40), "early speech misclassified as post-wake silence");

    // The detector can fire while a vowel is still loud. The weaker
    // fallback must never move the boundary into an early command.
    pcm = longer;
    fill(0, 155, 950);
    fill(0, 10, 1200);
    fill(10, 10, 400);
    const auto decaying = pcm;
    Check(!SoftenJoinedWake(pcm, 39) && pcm == decaying, "short marker used early decay");
    Check(SoftenJoinedWake(pcm, 40) && pcm.size() == decaying.size() &&
          pcm.front() == 0 && pcm[13 * kFrame] == 200 &&
          std::equal(pcm.begin() + 16 * kFrame, pcm.end(), decaying.begin() + 16 * kFrame),
          "early decay changed the overlapping command");
    pcm = decaying;
    fill(35, 2, 100);
    fill(40, 10, 20);
    const auto paused = pcm;
    Check(SoftenJoinedWake(pcm, 40) && pcm[14 * kFrame] == 200 &&
          std::equal(pcm.begin() + 16 * kFrame, pcm.end(), paused.begin() + 16 * kFrame),
          "a pause at the marker changed the end of the early fade");
    pcm = decaying;
    pcm.resize(120 * kFrame - 1);
    Check(!SoftenJoinedWake(pcm, 40), "early decay lacks the full observation window");
    pcm = decaying;
    fill(0, 6, 100);
    Check(!SoftenJoinedWake(pcm, 40), "late first word mistaken for a wake");
    pcm = decaying;
    fill(10, 4, 20);
    const auto reply = pcm;
    Check(!SoftenJoinedWake(pcm, 40) && pcm == reply, "new onset after decay was changed");
    pcm = decaying;
    fill(0, 20, 400);
    Check(!SoftenJoinedWake(pcm, 40), "a future loud onset enabled attenuation");
    fill(7, 1, 8000);
    Check(!SoftenJoinedWake(pcm, 40), "a single peak qualified as a decaying wake");
    pcm = decaying;
    fill(12, 8, 1200);
    Check(!SoftenJoinedWake(pcm, 40), "a 20 ms dip qualified as sustained decay");
    pcm = decaying;
    fill(20, 11, 500);
    const auto fading = pcm;
    Check(SoftenJoinedWake(pcm, 40) && pcm[22 * kFrame] == 0 && pcm[23 * kFrame] == 167 &&
          std::equal(pcm.begin() + 25 * kFrame, pcm.end(), fading.begin() + 25 * kFrame),
          "fade after a decaying wake failed to preserve the quiet following word");

    pcm = decaying;
    fill(20, 10, 300);
    fill(29, 1, 950);
    const auto second_word = pcm;
    Check(SoftenJoinedWake(pcm, 40) && std::equal(pcm.begin() + 16 * kFrame, pcm.end(),
                                                  second_word.begin() + 16 * kFrame),
          "a loud second syllable did not protect the earlier onset");

    // A second, louder vowel can end in a convincing gap. At this
    // point the first command words are already in the pre-roll.
    pcm = longer;
    fill(0, 30, 500);
    fill(16, 6, 1150);
    const auto raised_word = pcm;
    Check(!SoftenJoinedWake(pcm, 40) && pcm == raised_word,
          "louder early word discarded before a late pause");
    fill(16, 6, 950);
    Check(SoftenJoinedWake(pcm, 40), "ordinary level variation vetoed a separated wake");

    // The first command word can end just before the gap. Preserve
    // sustained consonant energy even without a second loud vowel.
    pcm = longer;
    fill(0, 30, 600);
    auto consonant = [&](int amplitude) {
        for (std::size_t i = 22 * kFrame; i < 27 * kFrame; ++i)
            pcm[i] = (i % 2 ? amplitude : -amplitude) + 600;
    };
    consonant(110);
    const auto protected_word = pcm;
    Check(!SoftenJoinedWake(pcm, 40) && pcm == protected_word,
          "consonant before a gap lost from overlapping command");
    fill(22, 1, 600);
    Check(SoftenJoinedWake(pcm, 40), "brief high-frequency noise prevented wake treatment");
    pcm = protected_word;
    consonant(70);
    Check(SoftenJoinedWake(pcm, 40), "weak high-frequency noise prevented wake treatment");

}

void TestNoisyMargins() {
    using namespace lva::audio::external_speech;
    std::vector<std::int16_t> input(2 * kSampleRate, 20);
    auto fill = [&](int first, int count, int level) {
        std::fill_n(input.begin() + first * kFrame, count * kFrame, level);
    };
    auto detect = [&] { return Detect(input, FrameLevels(input)); };
    fill(0, 8, 45);
    fill(8, 80, 200);
    fill(140, 3, 45);
    const auto isolated = detect();
    Check(isolated.confirmed && isolated.start <= kLead && isolated.end < 100 * kFrame,
          "isolated background stretched the command");
    fill(140, 12, 45);
    Check(detect().end >= 150 * kFrame, "quiet last word was truncated");
    fill(0, 200, 20);
    fill(0, 120, 45);
    Check(detect().confirmed, "low contrast speech was lost");
    fill(0, 200, 20);
    fill(0, 10, 45);
    fill(50, 70, 200);
    fill(175, 3, 45);
    Check(detect().start == 0, "soft leading word was lost");

    fill(0, 200, 20);
    for (int i : {0, 20, 40, 145, 165, 185}) fill(i, 3, 45);
    fill(70, 40, 250);
    Check(detect().start == 40 * kFrame && detect().end < 115 * kFrame,
          "intermittent noise widened both margins");
    fill(20, 10, 45);
    fill(165, 10, 45);
    Check(detect().start <= 20 * kFrame && detect().end >= 175 * kFrame,
          "quiet words across long pauses were lost");

    input.assign(3 * kSampleRate, 6);
    fill(0, 12, 40);
    fill(12, 110, 960);
    fill(225, 4, 18);
    const auto short_command = detect();
    Check(short_command.confirmed && short_command.start == 0 &&
          short_command.end >= 140 * kFrame && short_command.end <= 150 * kFrame,
          "short command lost pre-roll or retained a long noise tail");
    fill(220, 16, 28);
    Check(detect().end >= 230 * kFrame, "quiet continuation after a pause was trimmed");
    fill(220, 16, 6);
    fill(226, 5, 75);
    Check(detect().end >= 230 * kFrame, "brief trailing word was trimmed");

    // Sub-count changes in a low noise estimate must not move the end
    // by nearly a second when a quiet word straddles the veto threshold.
    input.assign(3 * kSampleRate, 4);
    fill(0, 110, 900);
    fill(225, 7, 15);
    auto levels = FrameLevels(input);
    for (float floor : {3.75f, 3.85f}) {
        std::replace_if(levels.begin(), levels.end(), [](float r) { return r < 5.f; }, floor);
        Check(Detect(input, levels).end >= 230 * kFrame, "unstable quiet tail boundary");
    }
}

void TestOptions() {
    lva::app::CliOptions cli;
    auto& options = cli.wyoming;
    lva::app::CliOptions defaults;
    Check(Parse({"lva"}, defaults) && defaults.wyoming.stt && defaults.wyoming.tts,
          "both engines should be shared by default");
    for (const auto& args : {std::vector<std::string>{"lva", "--disable-wyoming"},
                             {"lva", "--disable-wyoming", "--wyoming-stt"},
                             {"lva", "--wyoming-tts", "--disable-wyoming"}}) {
        lva::app::CliOptions disabled;
        Check(Parse(args, disabled) && !disabled.wyoming.stt && !disabled.wyoming.tts,
              "disable-wyoming must take precedence over service selection");
    }
    lva::app::CliOptions legacy;
    Check(Parse({"lva", "--port", "10201"}, legacy) && legacy.wyoming.stt && !legacy.wyoming.tts,
          "default TTS port conflicted with ESPHome");
    lva::app::CliOptions stt_only;
    Check(Parse({"lva", "--wyoming-stt"}, stt_only) && stt_only.wyoming.stt && !stt_only.wyoming.tts,
          "STT-only selection");
    Check(options.stt_port == 10301 && options.tts_port == 10201, "unexpected port defaults");
    Check(Parse({"lva", "--wyoming-tts", "--wyoming-bind", "127.0.0.1", "--wyoming-allow-host",
                 "192.168.0.10", "--wyoming-tts-port", "21000", "--wyoming-idle-unload", "5"}, cli),
          "valid options rejected");
    Check(options.tts && !options.stt && options.tts_port == 21000 && options.idle_seconds == 5,
          "TTS-only selection");
    for (auto args : {std::vector<std::string>{"lva", "--wyoming-tts-port", "10301"},
                      {"lva", "--wyoming-stt-port", "0"}, {"lva", "--wyoming-stt-port", "65536"},
                      {"lva", "--wyoming-allow-host", "0.0.0.0"}, {"lva", "--wyoming-bind", "bad"},
                      {"lva", "--wyoming-idle-unload", "-1"}}) {
        lva::app::CliOptions invalid;
        Check(!Parse(args, invalid), "invalid option accepted");
    }
}

void TestProtocol() {
    int sockets[2];
    Check(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair");
    lva::wyoming::Protocol reader(sockets[0]), writer(sockets[1]);
    const std::string header =
        R"({"type":"audio-chunk","data":{"rate":16000},"data_length":11,"payload_length":4})"
        "\n" R"({"width":2})";
    const std::string pcm("\0\n\r\xff", 4);
    for (char byte : header + pcm) Check(write(sockets[1], &byte, 1) == 1, "short write");
    writer.Write("audio-stop");
    auto chunk = reader.Read();
    Check(chunk.data.at("rate") == 16000 && chunk.data.at("width") == 2, "data merge");
    Check(chunk.payload == std::vector<std::uint8_t>({0, 10, 13, 255}), "payload corruption");
    Check(reader.Read().type == "audio-stop", "lost next header");
    close(sockets[0]);
    close(sockets[1]);
}

void TestQuietTail() {
    using namespace lva::audio::external_speech;
    std::vector<std::int16_t> pcm(3 * kSampleRate, 7);
    Check(QuietTailRetry(pcm).empty(), "room tone produced a retry");
    std::fill_n(pcm.begin(), 20 * kFrame, 700);
    Check(QuietTailRetry(pcm).empty(), "a single burst produced a retry");
    std::fill_n(pcm.begin() + 50 * kFrame, 60 * kFrame, 700);
    const auto retry = QuietTailRetry(pcm);
    Check(!retry.empty() && retry.size() < pcm.size() && retry[kLead] > 0.f,
          "blank retry failed to keep the first syllable and remove room tone");
    std::fill_n(pcm.begin() + 240 * kFrame, 10 * kFrame, 60);
    Check(QuietTailRetry(pcm).empty(), "late word lost to a noise-tail retry");
}

void TestDelayedCommand() {
    using namespace lva::audio;
    using namespace external_speech;
    WakePrefix wake;
    std::vector<std::int16_t> pcm(4 * kSampleRate), pair, raw;
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        pcm[i] = i % 200;
        pair.push_back(pcm[i]);
        pair.push_back(i >= 2 * kSampleRate && i < 3 * kSampleRate ? (i % 2 ? 60 : -60) : 1);
    }
    for (int pre_roll : {120, 400}) {
        wake.Remember(pcm, pre_roll);
        wake.Append(pair);
        ++pcm.back();
        Check(wake.Take(pcm, &raw) == std::size_t(pre_roll / 10) && raw.empty(),
              "changed end released paired audio");
        --pcm.back();
        wake.Remember(pcm, pre_roll);
        wake.Append(std::span<const std::int16_t>(pair).first(pair.size() - 2));
        wake.Take(pcm, &raw);
        Check(raw.empty(), "partial pair used for delayed speech");
        wake.Remember(pcm, pre_roll);
        wake.Append(pair);
        wake.Take(pcm, &raw);
        Check(raw.size() == pcm.size() && !DelayedRetry(raw).empty(), "delayed command missing");
        Check(DelayedRetry(std::span<const std::int16_t>(raw).first(3 * kSampleRate)).empty(),
              "joined command used delayed retry");
        std::fill_n(raw.begin(), kSampleRate, 60);
        Check(DelayedRetry(raw).empty(), "continuous speech retried as delayed");
        std::fill(raw.begin(), raw.end(), 1);
        raw.back() = 80;
        Check(DelayedRetry(raw).empty(), "isolated click accepted for retry");
    }
    pcm.resize(5 * kSampleRate + 1);
    pair.resize(2 * pcm.size());
    wake.Remember(pcm, 400);
    wake.Append(pair);
    wake.Take(pcm, &raw);
    Check(raw.empty(), "paired retry exceeded memory limit");
}

void TestPairedAudio() {
    using namespace lva::audio;
    WakePrefix wake;
    std::vector<std::int16_t> speech(32000), pair, raw;
    for (std::size_t i = 0; i < speech.size(); ++i) {
        speech[i] = i % 200;
        pair.push_back(speech[i]);
        pair.push_back(-speech[i]);
    }
    wake.Remember(speech, 400);
    wake.Append(pair);
    Check(wake.Take(speech, &raw) == 40 && raw.size() == 25600, "paired prefix length");
    Check(raw.back() == -speech[raw.size() - 1], "paired channel lost alignment");
    Check(!wake.Take(speech, &raw) && raw.empty(), "paired raw audio reused");
    wake.Remember(speech, 400);
    wake.Append(pair);
    ++speech[2000];
    Check(wake.Take(speech, &raw) == 40 && raw.empty(), "changed stream used raw channel");
    wake.Remember(speech, 400);
    wake.Append(pair);
    wake.Clear();
    Check(!wake.Take(speech, &raw) && raw.empty(), "cleared pair remained available");
    Check(external_speech::RetryInput(speech, 16000).size() == 21280, "retry duration");
    Check(external_speech::RetryInput({}, 16000).empty(), "missing paired audio accepted");
    for (std::size_t i = 0; i < speech.size(); ++i) speech[i] = 1000 + (i % 2 ? 80 : -80);
    Check(external_speech::JoinedRetry({}).empty(), "short joined input accepted");
    std::vector<std::int16_t> joined(32000);
    std::fill_n(joined.begin(), 3200, 1200);
    Check(external_speech::JoinedRetry(joined).empty(), "isolated wake treated as joined");
    std::fill(joined.begin() + 4800, joined.begin() + 16000, 1200);
    const auto original = joined;
    const auto retry = external_speech::JoinedRetry(joined);
    Check(joined == original && retry.size() > 10000, "retry changed the primary input");
    Check(retry[3200] > 0 && retry[3200] < 0.05f * retry[8000] &&
          retry[8000] == retry[9600], "retry removed audio or attenuated the joined onset");
    const auto high_passed = external_speech::RetryInput(speech, 16000);
    Check(high_passed.size() == 21280 && high_passed[0] == 0.f &&
          high_passed[3200] < -0.35f && high_passed[3201] > 0.35f,
          "strong DC offset masked the paired mic retry");
    for (auto& sample : speech) sample -= 1000;
    const auto clean = external_speech::RetryInput(speech, 16000);
    Check(clean.size() == high_passed.size() && clean[3200] == -12000.f / 32768.f &&
          clean[3201] == 12000.f / 32768.f, "clean paired mic changed");
}

void TestStreamingRecognition() {
    using Engines = lva::audio::SpeechEngineManager;
    using Priority = Engines::Priority;
    Engines engines({}, {}, false, 1);
    engines.SetSharing(true);
    for (bool interrupt : {false, true}) {
        std::atomic<bool> tts_cancel{false}, stt_cancel{false}, recognized{false};
        std::promise<void> started;
        auto streaming = std::async(std::launch::async, [&] {
            return engines.Run(Priority::Tts, &tts_cancel, [&] {
                started.set_value();
                const auto deadline = std::chrono::steady_clock::now() + 3s;
                while (!recognized && !tts_cancel && std::chrono::steady_clock::now() < deadline) {
                    engines.YieldToStt();
                    std::this_thread::sleep_for(1ms);
                }
                return recognized && !tts_cancel;
            });
        });
        started.get_future().wait();
        const bool ok = engines.Run(Priority::Stt, &stt_cancel, [&] {
            if (interrupt) engines.SetLocalListening(true);
            recognized = true;
            return !stt_cancel;
        });
        const bool resumed = streaming.get();
        Check(recognized && ok != interrupt && resumed != interrupt, "streaming recognition failed");
        Check(tts_cancel == interrupt && stt_cancel == interrupt, "lost nested cancellation");
        engines.SetLocalListening(false);
    }
}

void TestPreemption() {
    using Engines = lva::audio::SpeechEngineManager;
    using Priority = Engines::Priority;
    Engines engines({}, {}, false, 1);
    std::atomic<bool> cancelled{false};
    Check(!engines.Run(Priority::Tts, &cancelled, [] { return true; }), "disabled job ran");
    engines.SetSharing(true);
    for (bool disable : {false, true}) {
        cancelled = false;
        std::promise<void> started;
        auto running = started.get_future();
        auto remote = std::async(std::launch::async, [&] {
            return engines.Run(Priority::Tts, &cancelled, [&] {
                started.set_value();
                auto until = std::chrono::steady_clock::now() + 3s;
                while (!cancelled && std::chrono::steady_clock::now() < until)
                    std::this_thread::sleep_for(1ms);
                return !cancelled;
            });
        });
        Check(running.wait_for(3s) == std::future_status::ready, "task did not start");
        if (disable) engines.SetSharing(false);
        else engines.SetLocalListening(true);
        Check(!remote.get() && cancelled, "shared job was not cancelled");
        cancelled = false;
        Check(!engines.Run(Priority::Stt, &cancelled, [] { return true; }), "unsafe remote task");
        Check(engines.Run(Priority::Local, nullptr, [] { return true; }), "local task blocked");
        engines.SetLocalListening(false);
    }
}
}  // namespace

int main() {
    TestNoisyMargins();
    TestLocalWake();
    TestTruncatedLoops();
    TestJoinedWake();
    TestOptions();
    TestProtocol();
    TestPreemption();
    TestPairedAudio();
    TestQuietTail();
    TestDelayedCommand();
    TestStreamingRecognition();
}
