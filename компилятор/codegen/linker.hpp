#pragma once

#include <filesystem>
#include <string>

namespace splav::codegen
{

std::string link(const std::filesystem::path& object, const std::filesystem::path& output);

}
