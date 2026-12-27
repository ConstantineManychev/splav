#include "codegen/mangle.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace splav::codegen
{

namespace
{

constexpr uint32_t BASE = 36;
constexpr uint32_t T_MIN = 1;
constexpr uint32_t T_MAX = 26;
constexpr uint32_t SKEW = 38;
constexpr uint32_t DAMP = 700;
constexpr uint32_t INITIAL_BIAS = 72;
constexpr uint32_t INITIAL_CODE = 128;
constexpr uint32_t PRIVATE_USE = 0xE000;
constexpr std::string_view SEPARATOR = "::";
constexpr std::string_view PREFIX = "_S";

bool plain(uint32_t code)
{
    return (code >= 'a' && code <= 'z') || (code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == '_';
}

std::vector<uint32_t> codePoints(std::string_view text)
{
    std::vector<uint32_t> result;
    for (size_t position = 0; position < text.size();)
    {
        const uint32_t lead = static_cast<unsigned char>(text[position]);
        const size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        uint32_t code = length == 1 ? lead : lead & (0xFFu >> (length + 1));
        for (size_t offset = 1; offset < length && position + offset < text.size(); ++offset)
        {
            code = (code << 6) | (static_cast<unsigned char>(text[position + offset]) & 0x3Fu);
        }
        position += length;
        result.push_back(code < INITIAL_CODE && !plain(code) ? PRIVATE_USE + code : code);
    }
    return result;
}

char digit(uint32_t value)
{
    return static_cast<char>(value < 26 ? 'a' + value : '0' + value - 26);
}

uint32_t adapt(uint32_t delta, uint32_t points, bool first)
{
    delta /= first ? DAMP : 2;
    delta += delta / points;
    uint32_t shift = 0;
    while (delta > ((BASE - T_MIN) * T_MAX) / 2)
    {
        delta /= BASE - T_MIN;
        shift += BASE;
    }
    return shift + (BASE - T_MIN + 1) * delta / (delta + SKEW);
}

std::string punycode(const std::vector<uint32_t>& input)
{
    std::string output;
    for (const uint32_t code : input)
    {
        if (code < INITIAL_CODE)
        {
            output.push_back(static_cast<char>(code));
        }
    }
    const uint32_t basic = static_cast<uint32_t>(output.size());
    if (basic > 0)
    {
        output.push_back('_');
    }
    uint32_t handled = basic;
    uint32_t bound = INITIAL_CODE;
    uint32_t delta = 0;
    uint32_t bias = INITIAL_BIAS;
    while (handled < input.size())
    {
        uint32_t next = std::numeric_limits<uint32_t>::max();
        for (const uint32_t code : input)
        {
            next = code >= bound ? std::min(next, code) : next;
        }
        delta += (next - bound) * (handled + 1);
        bound = next;
        for (const uint32_t code : input)
        {
            delta += code < bound ? 1 : 0;
            if (code != bound)
            {
                continue;
            }
            uint32_t rest = delta;
            for (uint32_t position = BASE;; position += BASE)
            {
                const uint32_t threshold = position <= bias ? T_MIN
                    : position >= bias + T_MAX              ? T_MAX
                                                            : position - bias;
                if (rest < threshold)
                {
                    break;
                }
                output.push_back(digit(threshold + (rest - threshold) % (BASE - threshold)));
                rest = (rest - threshold) / (BASE - threshold);
            }
            output.push_back(digit(rest));
            bias = adapt(delta, handled + 1, handled == basic);
            delta = 0;
            ++handled;
        }
        ++delta;
        ++bound;
    }
    return output;
}

std::string component(std::string_view text)
{
    if (std::all_of(text.begin(), text.end(), [](char symbol) { return plain(static_cast<unsigned char>(symbol)); }))
    {
        return std::to_string(text.size()) + "_" + std::string(text);
    }
    const std::string encoded = punycode(codePoints(text));
    return "u" + std::to_string(encoded.size()) + "_" + encoded;
}

}

std::string mangle(std::string_view name)
{
    std::string result(PREFIX);
    for (;;)
    {
        const size_t split = name.find(SEPARATOR);
        result += component(name.substr(0, split));
        if (split == std::string_view::npos)
        {
            return result;
        }
        name.remove_prefix(split + SEPARATOR.size());
    }
}

}
