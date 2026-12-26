#pragma once

#include "sema/declarations.hpp"
#include "sema/syntax_view.hpp"
#include "sema/types.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace splav
{

using NodeKey = std::pair<uint32_t, const GreenNode*>;

inline NodeKey nodeKey(const SyntaxNodeView& node)
{
    return {node.offset(), node.green()};
}

enum class NameKind
{
    Local,
    Self,
    Function,
    Constant,
    Variant,
    Type,
    Module,
};

struct NameFact
{
    NameKind kind = NameKind::Local;
    uint32_t declaration = 0;
    const FunctionInfo* function = nullptr;
    Module* module = nullptr;
    SyntaxNodeView constant;
    TypePtr type;
    std::string variant;
};

enum class CalleeKind
{
    Function,
    Dynamic,
    Derived,
    Variant,
    Value,
    Intrinsic,
};

struct CallFact
{
    CalleeKind kind = CalleeKind::Function;
    const FunctionInfo* function = nullptr;
    std::vector<std::pair<std::string, TypePtr>> bindings;
    TypePtr receiver;
    TypePtr result;
    std::string name;
};

struct Facts
{
    std::map<NodeKey, TypePtr> types;
    std::map<NodeKey, TypePtr> expected;
    std::map<NodeKey, NameFact> names;
    std::map<NodeKey, CallFact> calls;
    std::map<NodeKey, CallFact> operators;
    std::map<NodeKey, std::vector<CallFact>> iterations;
    std::map<NodeKey, bool> decisions;
    std::map<uint32_t, TypePtr> locals;
    std::set<NodeKey> partialMatches;
    std::map<NodeKey, TypePtr> patterns;
    TypePtr self;
    TypePtr result;
};

}
