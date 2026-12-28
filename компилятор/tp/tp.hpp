#pragma once

#include "sema/layout.hpp"
#include "sema/types.hpp"
#include "syntax/syntax_kind.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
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
    Static,
    Tuple,
    Range,
    Field,
    Label,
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

enum class Operator
{
    None,
    Add,
    Subtract,
    Multiply,
    Divide,
    Remainder,
    WrappingAdd,
    WrappingSubtract,
    WrappingMultiply,
    CheckedAdd,
    CheckedSubtract,
    CheckedMultiply,
    BitAnd,
    BitOr,
    BitXor,
    ShiftLeft,
    ShiftRight,
    Equal,
    NotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
};

enum class Conversion
{
    None,
    Never,
    Some,
    ShareReference,
    ShareSlice,
    Dynamic,
    Function,
    Reference,
    DropSentinel,
    ToPointer,
    Result,
    Unique,
    Pointer,
    Rejected,
};

struct Scalar
{
    std::variant<bool, uint64_t, double, std::string> value;
    bool negative = false;
};

struct Node
{
    Op op = Op::Error;
    TypePtr type;
    uint32_t offset = 0;
    std::string text;
    uint32_t index = NO_LOCAL;
    std::vector<uint32_t> cleanup;
    std::vector<Node> children;
    Operator operation = Operator::None;
    Conversion conversion = Conversion::None;
    std::optional<Scalar> literal;
    std::optional<Scalar> upper;
    std::vector<uint32_t> captures;
    uint32_t wrapper = NO_LOCAL;
    bool copiesCaptures = false;
    bool inclusive = false;
    bool lowerBound = false;
    bool upperBound = false;
    bool guarded = false;
    bool incomplete = false;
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
    bool builtin = false;
    bool test = false;
    bool foreignHeader = false;
    bool valueParameters = false;
    bool approximate = false;
    bool noBuiltins = false;
    bool suspends = false;
    std::string foreign;
    std::string symbol;
    std::vector<Local> locals;
    std::vector<Cleanup> cleanups;
    Node body;
};

struct Field
{
    std::string name;
    TypePtr type;
    uint64_t offset = 0;
};

struct Variant
{
    std::string name;
    std::vector<TypePtr> payload;
    std::vector<uint64_t> offsets;
};

struct TypeEntry
{
    std::string name;
    bool enumeration = false;
    bool columns = false;
    Layout layout;
    uint64_t tagBytes = 0;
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

struct ComparisonMethods
{
    std::string type;
    std::string equality;
    std::string ordering;
};

struct TraitEntry
{
    std::string name;
    std::vector<std::string> methods;
};

struct MethodTable
{
    std::string trait;
    std::string type;
    std::vector<std::string> methods;
};

struct Program
{
    std::vector<Function> functions;
    std::vector<TypeEntry> types;
    std::vector<Constant> constants;
    std::vector<ComparisonMethods> comparisons;
    std::vector<TraitEntry> traits;
    std::vector<MethodTable> tables;
    std::shared_ptr<const void> owner;
};

std::string typeName(const TypePtr& type);
Layout layoutOf(const Program& program, const TypePtr& type);
std::string opName(Op op);
Operator operatorOf(SyntaxKind kind);
std::string_view operatorSpelling(Operator operation);

}
