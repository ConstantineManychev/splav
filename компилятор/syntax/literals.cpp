#include "syntax/literals.hpp"

#include "unicode/unicode.hpp"

#include <charconv>
#include <cstddef>

namespace splav
{

namespace
{

std::string withoutSeparators(std::string_view text)
{
    std::string digits;
    for (const char symbol : text)
    {
        if (symbol != '_')
        {
            digits += symbol;
        }
    }
    return digits;
}

std::string_view quoted(std::string_view text)
{
    const size_t quote = text.find_first_of("\"'");
    if (quote == std::string_view::npos || text.size() < quote + 2)
    {
        return {};
    }
    return text.substr(quote + 1, text.size() - quote - 2);
}

std::string decodeEscapes(std::string_view body)
{
    std::string text;
    for (size_t position = 0; position < body.size();)
    {
        if (body[position] != '\\' || position + 1 >= body.size())
        {
            text += body[position++];
            continue;
        }
        const char kind = body[position + 1];
        position += 2;
        switch (kind)
        {
        case 'n':
            text += '\n';
            break;
        case 't':
            text += '\t';
            break;
        case 'r':
            text += '\r';
            break;
        case '0':
            text += '\0';
            break;
        case 'u':
        {
            const size_t close = body.find('}', position);
            uint32_t value = 0;
            std::from_chars(body.data() + position + 1, body.data() + close, value, 16);
            unicode::appendUtf8(text, static_cast<char32_t>(value));
            position = close + 1;
            break;
        }
        default:
            text += kind;
            break;
        }
    }
    return text;
}

}

std::optional<uint64_t> decodeInteger(std::string_view text)
{
    const std::string digits = withoutSeparators(text);
    int base = 10;
    std::string_view body = digits;
    if (body.starts_with("0x"))
    {
        base = 16;
        body.remove_prefix(2);
    }
    else if (body.starts_with("0b"))
    {
        base = 2;
        body.remove_prefix(2);
    }
    uint64_t magnitude = 0;
    const std::from_chars_result parsed = std::from_chars(body.data(), body.data() + body.size(), magnitude, base);
    if (parsed.ec != std::errc())
    {
        return std::nullopt;
    }
    return magnitude;
}

double decodeFloat(std::string_view text)
{
    const std::string digits = withoutSeparators(text);
    double parsed = 0;
    std::from_chars(digits.data(), digits.data() + digits.size(), parsed);
    return parsed;
}

char32_t decodeCharacter(std::string_view text)
{
    const std::string decoded = decodeEscapes(quoted(text));
    return unicode::decodeUtf8(decoded, 0).codePoint;
}

uint8_t decodeByte(std::string_view text)
{
    const std::string decoded = decodeEscapes(quoted(text));
    return static_cast<uint8_t>(decoded.empty() ? 0 : decoded.front());
}

std::string decodeString(std::string_view text)
{
    return decodeEscapes(quoted(text));
}

std::string decodeRawString(std::string_view raw)
{
    std::string text;
    bool first = true;
    while (!raw.empty())
    {
        const size_t end = raw.find('\n');
        std::string_view line = raw.substr(0, end);
        raw = end == std::string_view::npos ? std::string_view() : raw.substr(end + 1);
        const size_t content = line.find_first_not_of(" \t");
        line = content == std::string_view::npos ? std::string_view() : line.substr(content);
        if (line.starts_with("\\\\"))
        {
            line.remove_prefix(2);
        }
        if (!first)
        {
            text += '\n';
        }
        text += line;
        first = false;
    }
    return text;
}

}
