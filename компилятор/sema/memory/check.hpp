#pragma once

#include "sema/report.hpp"

#include <filesystem>
#include <optional>
#include <vector>

namespace splav
{
class Program;
struct Module;
}

namespace splav::memory
{

std::vector<Report> checkMemory(splav::Program& program, const splav::Module& module,
    const std::optional<std::filesystem::path>& snapshots, Language language = Language::Russian);

}
