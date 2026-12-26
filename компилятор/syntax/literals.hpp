#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace splav
{

std::optional<uint64_t> decodeInteger(std::string_view text);
double decodeFloat(std::string_view text);
char32_t decodeCharacter(std::string_view text);
uint8_t decodeByte(std::string_view text);
std::string decodeString(std::string_view text);
std::string decodeRawString(std::string_view raw);

}
