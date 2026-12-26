#pragma once

#include "tp/tp.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace splav::tp
{

struct Violation
{
    std::string function;
    std::string module;
    uint32_t offset = 0;
    std::string message;
};

std::vector<Violation> validate(const Program& program);

}
