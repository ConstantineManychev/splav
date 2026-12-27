#include "support/number_text.hpp"

#include <array>
#include <charconv>
#include <cmath>

namespace splav
{

std::string floatText(double value, bool single)
{
    if (std::isnan(value))
    {
        return "NaN";
    }
    if (std::isinf(value))
    {
        return value < 0 ? "-inf" : "inf";
    }
    std::array<char, 64> buffer{};
    const std::to_chars_result result = single
        ? std::to_chars(buffer.data(), buffer.data() + buffer.size(), static_cast<float>(value))
        : std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    return std::string(buffer.data(), result.ptr);
}

}
