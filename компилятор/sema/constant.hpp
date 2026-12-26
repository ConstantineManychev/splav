#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace splav
{

struct ConstantValue
{
    enum class Kind
    {
        Unit,
        Bool,
        Integer,
        Float,
        Char,
        String,
        Record,
        Variant,
        Sequence,
        Type,
    };

    Kind kind = Kind::Unit;
    bool negative = false;
    uint64_t magnitude = 0;
    double real = 0;
    std::string text;
    uint32_t variant = 0;
    std::vector<ConstantValue> items;
};

}
