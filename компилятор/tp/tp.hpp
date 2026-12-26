#pragma once

#include "sema/types.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace splav::tp
{

enum class Op
{
    Error,
    Block,
    Let,
    Assign,
    CompoundAssign,
    Destructure,
    Evaluate,
    Discard,
    Return,
    Break,
    Continue,
    If,
    While,
    ForRange,
    ForEach,
    ForNext,
    Region,
    Through,
    Unsafe,
    Scope,
    Defer,
    Spawn,
    Literal,
    Local,
    Constant,
    FunctionRef,
    Variant,
    Struct,
    Array,
    Vector,
    Tuple,
    Range,
    Field,
    Element,
    Slice,
    Length,
    Call,
    CallValue,
    CallDynamic,
    CallDerived,
    Intrinsic,
    Binary,
    Negate,
    BitNot,
    Not,
    And,
    Or,
    Compare,
    Member,
    Matches,
    Cast,
    Convert,
    Borrow,
    Deref,
    Try,
    Comptime,
    Closure,
    Match,
    Arm,
    Join,
    Race,
    PatternAny,
    PatternBind,
    PatternLiteral,
    PatternConstant,
    PatternVariant,
    PatternStruct,
    PatternTuple,
    PatternOr,
};

constexpr uint32_t NO_LOCAL = UINT32_MAX;

struct Node
{
    Op op = Op::Error;
    TypePtr type;
    uint32_t offset = 0;
    std::string text;
    uint32_t index = NO_LOCAL;
    std::vector<uint32_t> cleanup;
    std::vector<Node> children;
};

struct Local
{
    std::string name;
    TypePtr type;
    bool mutableBinding = false;
};

enum class CleanupKind
{
    Deferred,
    EndRegion,
};

struct Cleanup
{
    CleanupKind kind = CleanupKind::Deferred;
    Node body;
};

struct Function
{
    std::string name;
    std::string module;
    std::vector<uint32_t> parameters;
    TypePtr result;
    bool regionParameter = false;
    bool external = false;
    bool test = false;
    std::vector<Local> locals;
    std::vector<Cleanup> cleanups;
    Node body;
};

struct Field
{
    std::string name;
    TypePtr type;
};

struct Variant
{
    std::string name;
    std::vector<TypePtr> payload;
};

struct TypeEntry
{
    std::string name;
    bool enumeration = false;
    std::vector<Field> fields;
    std::vector<Variant> variants;
};

struct Constant
{
    std::string name;
    std::string module;
    TypePtr type;
    std::vector<Local> locals;
    Node value;
};

struct Program
{
    std::vector<Function> functions;
    std::vector<TypeEntry> types;
    std::vector<Constant> constants;
    std::shared_ptr<const void> owner;
};

std::string typeName(const TypePtr& type);
std::string opName(Op op);

}
