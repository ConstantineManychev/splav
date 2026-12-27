#pragma once

#include "sema/syntax_view.hpp"
#include "sema/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace splav
{

struct Wide
{
    uint64_t low = 0;
    uint64_t high = 0;

    bool negative() const;
    std::optional<uint64_t> magnitude() const;
    std::string text() const;
    bool fits(const IntegerRange& range) const;

    bool operator==(const Wide&) const = default;
};

enum class FoldError
{
    None,
    DivisionByZero,
    NegativeShift,
    TooWide,
};

struct Folded
{
    Wide value;
    FoldError error = FoldError::None;
};

bool literalExpression(const SyntaxNodeView& node);
size_t literalOperands(const SyntaxNodeView& node);
Folded foldLiteral(const SyntaxNodeView& node);
Folded foldLiteral(const SyntaxNodeView& node, size_t operands);

}
