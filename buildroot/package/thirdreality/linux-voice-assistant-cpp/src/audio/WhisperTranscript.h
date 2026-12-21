#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace lva::audio::whisper_text {

inline std::vector<std::string_view> SplitWords(std::string& normalized) {
    constexpr std::string_view kDelimiters = " \t\r\n.,?!";
    for (char& c : normalized) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const std::string_view view(normalized);
    std::vector<std::string_view> words;
    for (auto begin = view.find_first_not_of(kDelimiters);
         begin != std::string_view::npos;) {
        const auto end = view.find_first_of(kDelimiters, begin);
        words.push_back(view.substr(begin, end - begin));
        begin = view.find_first_not_of(kDelimiters, end);
    }
    return words;
}

// A repeated suffix can follow a partly misheard first clause. It is
// evidence for a retry only. Do not delete a possible correction.
inline bool RepeatedTail(std::string text, std::size_t speech_ms = 0) {
    if (text.find_first_of("0123456789") != std::string::npos) return false;
    const auto words = SplitWords(text);
    // Require six words/second on the first pass. Reject repeats on
    // the second pass regardless of rate.
    if (words.size() < 8 || words.size() * 1000 < 6 * speech_ms) return false;
    for (std::size_t period = 1; period + 4 <= words.size(); ++period) {
        auto i = words.size();
        while (i > period && words[i - 1] == words[i - 1 - period]) --i;
        if (words.size() - i >= (period < 3 ? 6u : 4u)) return true;
    }
    return false;
}

struct RepeatContext {
    bool single_segment = false;
    bool at_limit = false;
    bool short_reply = false;
    bool single_burst = false;
    bool loop_stopped = false;
};

// Greedy decoding can repeat a whole phrase until it hits the token limit.
inline std::string CollapseRepeats(const std::string& text, RepeatContext ctx) {
    auto normalized = text;
    const auto words = SplitWords(normalized);
    const std::string_view view(normalized);
    // Keep the existing yes/no handling. For other single words, require
    // one acoustic event and independent evidence of a decoder loop.
    // Never infer a one-word reply from an ordinary doubled word.
    if (ctx.short_reply && words.size() > 1 &&
        std::all_of(words.begin() + 1, words.end(), [&](auto word) { return word == words.front(); })) {
        const auto first = words.front();
        const bool loop = ctx.single_segment && ctx.single_burst && first.size() > 1 &&
            first.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string_view::npos &&
            ((ctx.at_limit && words.size() >= 6) || (ctx.loop_stopped && words.size() == 3));
        if (first == "yes" || first == "no" || loop)
            return text.substr(first.data() - view.data(), first.size());
    }
    const auto word_end = [&](std::size_t count) {
        const auto word = words[count - 1];
        return static_cast<std::size_t>(word.data() - view.data()) + word.size();
    };
    const auto sentence_end = [&](std::size_t count) {
        const auto end = word_end(count);
        return end < text.size() && (text[end] == '.' || text[end] == '?' || text[end] == '!');
    };
    for (std::size_t phrase = 2; phrase <= words.size() / 2; ++phrase) {
        const bool sentence = sentence_end(phrase);
        // Short segments can hit the token limit mid-loop, sometimes
        // without punctuation. Match two full copies and the entire tail.
        // A loop may contain a duration or temperature. Still require
        // four actual words to avoid folding repeated digits or names.
        const bool repeated_clause = phrase >= 4 &&
            std::count_if(words.begin(), words.begin() + phrase, [](auto word) {
                return std::isalpha(static_cast<unsigned char>(word.front()));
            }) >= 4;
        // A third copy can be cut off after just one word. Only accept
        // that short a tail after two complete punctuated clauses.
        const bool sentences = sentence && sentence_end(phrase * 2);
        const bool partial = ctx.single_segment && (repeated_clause || sentences) &&
            words.size() >= phrase * 2 + (sentences && repeated_clause ? 1 : 2);
        const bool twice = sentence && words.size() == phrase * 2;
        if (words.size() < phrase * 3 && !twice && !partial) continue;

        std::size_t i = phrase;
        while (i < words.size() && words[i] == words[i % phrase]) ++i;
        // The token budget can cut off the unit following the final
        // number. Require two complete copies and the exact same digits.
        if (partial && repeated_clause && i >= 2 * phrase && i + 1 == words.size() &&
            words.back().find_first_not_of("0123456789") == std::string_view::npos) {
            const auto expected = words[i % phrase];
            if (expected.substr(0, expected.find_first_not_of("0123456789")) == words.back())
                ++i;
        }
        // A word can span several tokens. Only accept an unfinished
        // word at the hard decoder limit, after the third copy has
        // already begun. Preserve new words, numbers and corrections.
        if (ctx.at_limit && partial && repeated_clause && i > 2 * phrase && i + 1 == words.size() &&
            word_end(words.size()) == text.size() &&
            words.back().find_first_not_of("abcdefghijklmnopqrstuvwxyz'-") == std::string_view::npos &&
            words[i % phrase].find_first_not_of("abcdefghijklmnopqrstuvwxyz'-") == std::string_view::npos &&
            words[i % phrase].substr(0, words.back().size()) == words.back())
            ++i;
        if (i == words.size()) return text.substr(0, word_end(phrase) + (sentence ? 1 : 0));
    }
    return text;
}

}  // namespace lva::audio::whisper_text
