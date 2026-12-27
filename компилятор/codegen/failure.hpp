#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace splav::codegen
{

struct Failure
{
    std::string module;
    uint32_t offset = 0;
    std::string message;
};

using Locator = std::function<std::string(const std::string& module, uint32_t offset)>;

}
