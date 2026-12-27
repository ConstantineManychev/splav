#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace splav
{

std::filesystem::path executablePath();
std::optional<std::string> environmentVariable(std::string_view name);
std::optional<int> runProcess(const std::vector<std::string>& arguments);

}
