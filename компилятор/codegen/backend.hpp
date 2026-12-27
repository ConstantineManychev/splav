#pragma once

#include "codegen/failure.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace splav::tp
{
struct Program;
}

namespace splav::codegen
{

enum class Artifact
{
    Executable,
    Object,
    LlvmIr,
    Mlir,
};

struct Options
{
    Artifact artifact = Artifact::Executable;
    std::filesystem::path output;
    unsigned optimization = 2;
};

struct Result
{
    std::vector<Failure> unsupported;
    std::string error;

    bool succeeded() const
    {
        return unsupported.empty() && error.empty();
    }
};

bool available();
Result build(const tp::Program& program, const std::string& entryModule, const Locator& locate, const Options& options);

}
