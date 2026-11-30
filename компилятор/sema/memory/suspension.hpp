#pragma once

#include "sema/memory/program.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace splav::memory
{

struct Findings;

struct SuspensionEntry
{
    enum class Kind
    {
        Call,
        Value,
        Source,
    };

    Kind kind = Kind::Call;
    const FunctionDecl* callee = nullptr;
    const Node* node = nullptr;
    std::string description;
    std::optional<std::string> parameter;
    std::vector<std::pair<std::string, const Node*>> closures;
    bool dynamic = false;
};

struct SuspensionStep
{
    const Node* node = nullptr;
    SuspensionEntry::Kind kind = SuspensionEntry::Kind::Call;
    const FunctionDecl* callee = nullptr;
    std::string description;
    Unit* unit = nullptr;
    bool primitive = false;
};

struct SuspensionVertex
{
    Unit* unit = nullptr;
    std::string name;
    bool forbidden = false;
};

class SuspensionGraph
{
public:
    void record(const FunctionDecl& function, SuspensionEntry entry);
    void check(const Program& program, Findings& findings) const;

private:
    using Path = std::vector<SuspensionStep>;

    std::map<const Node*, Path> paths() const;
    std::optional<Path> pathOf(
        const SuspensionEntry& entry, Unit* unit, const std::map<const Node*, Path>& known) const;

    std::vector<const Node*> order;
    std::map<const Node*, SuspensionVertex> vertices;
    std::map<const Node*, std::vector<SuspensionEntry>> entries;
    std::set<std::tuple<const Node*, int, const void*, const Node*>> seen;
};

}
