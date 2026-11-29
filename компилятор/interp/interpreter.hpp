#pragma once

#include "sema/program.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace splav
{

constexpr int PANIC_EXIT_CODE = 101;
constexpr uint64_t DEFAULT_COMPTIME_STEP_BUDGET = 1'000'000;

uint64_t comptimeStepBudget();
void setComptimeStepBudget(uint64_t budget);
constexpr int FAILURE_EXIT_CODE = 1;

struct RunOptions
{
    std::vector<std::string> arguments;
    std::function<void(bool error, std::string_view text)> write;
};

struct TestOutcome
{
    std::string name;
    bool passed = false;
    bool skipped = false;
    std::string message;
};

int runProgram(Program& program, Module& entry, const RunOptions& options);
std::vector<TestOutcome> runTests(Program& program, Module& module, const RunOptions& options);

}
