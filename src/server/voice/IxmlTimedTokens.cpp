#include "server/voice/IxmlTimedTokens.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fmt/format.h>
#include <string>

#include "server/namespace-stuffs.h"

namespace creatures::voice {

std::string packTimedTokens(const std::vector<TimedToken> &tokens) {
    std::string packed;
    packed.reserve(tokens.size() * 20);
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) {
            packed += ';';
        }
        packed += fmt::format("{:.{}f} {:.{}f} ", tokens[i].start, kIxmlTimeDecimals, tokens[i].end, kIxmlTimeDecimals);
        // Guard the entry separator so a stray ';' can't corrupt the packing.
        std::string safe = tokens[i].token;
        std::replace(safe.begin(), safe.end(), ';', ',');
        packed += safe;
    }
    return packed;
}

std::vector<TimedToken> parseTimedTokens(std::string_view packed) {
    std::vector<TimedToken> out;
    // Bound both the input to strtod and its scan. Some supported libc++
    // versions do not implement floating-point from_chars.
    const auto seconds = [](std::string_view field, double &value) {
        if (field.empty() || field.size() > 32 || field.find_first_not_of("0123456789.") != std::string_view::npos)
            return false;
        const std::string text(field);
        char *end = nullptr;
        value = std::strtod(text.c_str(), &end);
        return end == text.c_str() + text.size() && std::isfinite(value);
    };
    while (!packed.empty()) {
        const auto semi = packed.find(';');
        const auto entry = packed.substr(0, semi);
        const auto sp1 = entry.find(' ');
        const auto sp2 = sp1 == entry.npos ? entry.npos : entry.find(' ', sp1 + 1);
        TimedToken token{};
        if (sp2 == entry.npos || sp2 + 1 == entry.size() || semi == packed.size() - 1 ||
            !seconds(entry.substr(0, sp1), token.start) || !seconds(entry.substr(sp1 + 1, sp2 - sp1 - 1), token.end) ||
            token.end < token.start) {
            warn("Ignoring incomplete iXML timing track at entry {}", out.size() + 1);
            return {};
        }
        token.token = entry.substr(sp2 + 1);
        out.push_back(std::move(token));
        if (semi == packed.npos)
            break;
        packed.remove_prefix(semi + 1);
    }
    return out;
}

} // namespace creatures::voice
