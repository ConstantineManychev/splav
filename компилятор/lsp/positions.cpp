#include "lsp/positions.hpp"

#include "support/utf8_path.hpp"

#include <algorithm>

namespace splav::lsp
{

namespace
{

constexpr std::string_view FILE_SCHEME = "file://";

uint32_t unitsOf(char symbol)
{
    const auto byte = static_cast<unsigned char>(symbol);
    if ((byte & 0xC0) == 0x80)
    {
        return 0;
    }
    return byte >= 0xF0 ? 2 : 1;
}

int hexValue(char symbol)
{
    if (symbol >= '0' && symbol <= '9')
    {
        return symbol - '0';
    }
    if (symbol >= 'a' && symbol <= 'f')
    {
        return symbol - 'a' + 10;
    }
    if (symbol >= 'A' && symbol <= 'F')
    {
        return symbol - 'A' + 10;
    }
    return -1;
}

bool unreserved(char symbol)
{
    constexpr std::string_view SAFE = "-._~/:";
    return (symbol >= 'a' && symbol <= 'z') || (symbol >= 'A' && symbol <= 'Z') || (symbol >= '0' && symbol <= '9')
        || SAFE.find(symbol) != std::string_view::npos;
}

}

LineIndex::LineIndex(std::string_view source) : text(source), starts{0}
{
    for (size_t index = 0; index < text.size(); ++index)
    {
        if (text[index] == '\n')
        {
            starts.push_back(static_cast<uint32_t>(index + 1));
        }
    }
}

Position LineIndex::position(uint32_t offset) const
{
    const uint32_t bounded = std::min(offset, static_cast<uint32_t>(text.size()));
    const auto next = std::upper_bound(starts.begin(), starts.end(), bounded);
    const size_t line = static_cast<size_t>(next - starts.begin()) - 1;
    Position result{static_cast<uint32_t>(line), 0};
    for (uint32_t index = starts[line]; index < bounded; ++index)
    {
        result.character += unitsOf(text[index]);
    }
    return result;
}

uint32_t LineIndex::offset(Position position) const
{
    if (position.line >= starts.size())
    {
        return static_cast<uint32_t>(text.size());
    }
    uint32_t index = starts[position.line];
    uint32_t units = 0;
    while (index < text.size() && text[index] != '\n')
    {
        const uint32_t step = unitsOf(text[index]);
        if (step != 0 && units >= position.character)
        {
            break;
        }
        units += step;
        ++index;
    }
    return index;
}

std::optional<std::filesystem::path> pathFromUri(std::string_view uri)
{
    if (!uri.starts_with(FILE_SCHEME))
    {
        return std::nullopt;
    }
    std::string_view rest = uri.substr(FILE_SCHEME.size());
    std::string decoded;
    for (size_t index = 0; index < rest.size(); ++index)
    {
        if (rest[index] == '%' && index + 2 < rest.size() && hexValue(rest[index + 1]) >= 0
            && hexValue(rest[index + 2]) >= 0)
        {
            decoded += static_cast<char>(hexValue(rest[index + 1]) * 16 + hexValue(rest[index + 2]));
            index += 2;
        }
        else
        {
            decoded += rest[index];
        }
    }
    if (decoded.size() > 2 && decoded[0] == '/' && decoded[2] == ':')
    {
        decoded.erase(0, 1);
    }
    return pathFromUtf8(decoded);
}

std::string uriFromPath(const std::filesystem::path& path)
{
    std::string text = utf8FromPath(path);
    std::replace(text.begin(), text.end(), '\\', '/');
    if (!text.empty() && text.front() != '/')
    {
        text.insert(text.begin(), '/');
    }
    std::string result(FILE_SCHEME);
    constexpr std::string_view DIGITS = "0123456789ABCDEF";
    for (const char symbol : text)
    {
        if (unreserved(symbol))
        {
            result += symbol;
            continue;
        }
        const auto byte = static_cast<unsigned char>(symbol);
        result += '%';
        result += DIGITS[byte >> 4];
        result += DIGITS[byte & 0xF];
    }
    return result;
}

}
