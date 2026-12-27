#include "sema/literal_fold.hpp"

#include "syntax/literals.hpp"

#include <algorithm>
#include <vector>

namespace splav
{

using enum SyntaxKind;

namespace
{

constexpr uint64_t SIGN_BIT = uint64_t{1} << 63;
constexpr unsigned BITS = 128;
constexpr unsigned HALF = 64;
constexpr unsigned QUARTER = 32;
constexpr uint64_t QUARTER_MASK = 0xFFFFFFFFu;

struct Magnitude
{
    uint64_t low = 0;
    uint64_t high = 0;
};

Wide invert(const Wide& value)
{
    return {~value.low, ~value.high};
}

Wide addWithCarry(const Wide& left, const Wide& right, uint64_t carry)
{
    Wide result;
    result.low = left.low + right.low;
    uint64_t next = result.low < left.low ? 1 : 0;
    result.low += carry;
    next += result.low < carry ? 1 : 0;
    result.high = left.high + right.high + next;
    return result;
}

Wide negated(const Wide& value)
{
    return addWithCarry(invert(value), Wide{}, 1);
}

Magnitude magnitudeOf(const Wide& value)
{
    const Wide positive = value.negative() ? negated(value) : value;
    return {positive.low, positive.high};
}

bool atLeast(const Magnitude& left, const Magnitude& right)
{
    return left.high != right.high ? left.high > right.high : left.low >= right.low;
}

bool zero(const Magnitude& value)
{
    return value.low == 0 && value.high == 0;
}

std::optional<Wide> signedFrom(const Magnitude& magnitude, bool negative)
{
    const Wide value{magnitude.low, magnitude.high};
    const bool lowest = magnitude.high == SIGN_BIT && magnitude.low == 0;
    if (value.negative() && !(negative && lowest))
    {
        return std::nullopt;
    }
    return negative ? negated(value) : value;
}

Magnitude product(uint64_t left, uint64_t right)
{
    const uint64_t a = left & QUARTER_MASK;
    const uint64_t b = left >> QUARTER;
    const uint64_t c = right & QUARTER_MASK;
    const uint64_t d = right >> QUARTER;
    const uint64_t low = a * c;
    const uint64_t first = b * c + (low >> QUARTER);
    const uint64_t second = a * d + (first & QUARTER_MASK);
    return {(second << QUARTER) | (low & QUARTER_MASK), b * d + (first >> QUARTER) + (second >> QUARTER)};
}

std::optional<Wide> multiply(const Wide& left, const Wide& right)
{
    const Magnitude a = magnitudeOf(left);
    const Magnitude b = magnitudeOf(right);
    if (a.high != 0 && b.high != 0)
    {
        return std::nullopt;
    }
    Magnitude result = product(a.low, b.low);
    const Magnitude crossLeft = product(a.high, b.low);
    const Magnitude crossRight = product(a.low, b.high);
    if (crossLeft.high != 0 || crossRight.high != 0)
    {
        return std::nullopt;
    }
    for (const uint64_t part : {crossLeft.low, crossRight.low})
    {
        result.high += part;
        if (result.high < part)
        {
            return std::nullopt;
        }
    }
    return signedFrom(result, left.negative() != right.negative() && !zero(result));
}

void divideMagnitudes(const Magnitude& left, const Magnitude& right, Magnitude& quotient, Magnitude& remainder)
{
    quotient = {};
    remainder = {};
    for (unsigned position = BITS; position-- > 0;)
    {
        remainder.high = (remainder.high << 1) | (remainder.low >> (HALF - 1));
        const uint64_t source = position >= HALF ? left.high : left.low;
        remainder.low = (remainder.low << 1) | ((source >> (position % HALF)) & 1);
        if (atLeast(remainder, right))
        {
            const uint64_t borrow = remainder.low < right.low ? 1 : 0;
            remainder.low -= right.low;
            remainder.high -= right.high + borrow;
            (position >= HALF ? quotient.high : quotient.low) |= uint64_t{1} << (position % HALF);
        }
    }
}

Wide shiftedRight(const Wide& value, unsigned amount)
{
    Wide result = value;
    const uint64_t filling = value.negative() ? ~uint64_t{0} : 0;
    for (; amount >= HALF; amount -= HALF)
    {
        result = {result.high, filling};
    }
    if (amount > 0)
    {
        result.low = (result.low >> amount) | (result.high << (HALF - amount));
        result.high = (result.high >> amount) | (filling << (HALF - amount));
    }
    return result;
}

Wide shiftedLeft(const Wide& value, unsigned amount)
{
    Wide result = value;
    for (; amount >= HALF; amount -= HALF)
    {
        result = {0, result.low};
    }
    if (amount > 0)
    {
        result.high = (result.high << amount) | (result.low >> (HALF - amount));
        result.low <<= amount;
    }
    return result;
}

Folded failed(FoldError error)
{
    return {Wide{}, error};
}

Folded checked(const std::optional<Wide>& value)
{
    return value ? Folded{*value} : failed(FoldError::TooWide);
}

Folded shift(const Wide& value, const Wide& amount, bool left)
{
    if (amount.negative())
    {
        return failed(FoldError::NegativeShift);
    }
    const bool everything = amount.high != 0 || amount.low >= BITS;
    if (!left)
    {
        return Folded{shiftedRight(value, everything ? BITS - 1 : static_cast<unsigned>(amount.low))};
    }
    if (value == Wide{})
    {
        return Folded{value};
    }
    if (everything)
    {
        return failed(FoldError::TooWide);
    }
    const unsigned places = static_cast<unsigned>(amount.low);
    const Wide result = shiftedLeft(value, places);
    return shiftedRight(result, places) == value ? Folded{result} : failed(FoldError::TooWide);
}

Folded combine(SyntaxKind operation, const Wide& left, const Wide& right)
{
    const auto sameSign = [&] { return left.negative() == right.negative(); };
    switch (operation)
    {
    case Plus:
    {
        const Wide sum = addWithCarry(left, right, 0);
        return sameSign() && sum.negative() != left.negative() ? failed(FoldError::TooWide) : Folded{sum};
    }
    case Minus:
    {
        const Wide difference = addWithCarry(left, invert(right), 1);
        return !sameSign() && difference.negative() != left.negative() ? failed(FoldError::TooWide)
                                                                       : Folded{difference};
    }
    case Star:
        return checked(multiply(left, right));
    case Slash:
    case Percent:
    {
        if (right == Wide{})
        {
            return failed(FoldError::DivisionByZero);
        }
        Magnitude quotient;
        Magnitude remainder;
        divideMagnitudes(magnitudeOf(left), magnitudeOf(right), quotient, remainder);
        if (operation == Slash)
        {
            return checked(signedFrom(quotient, !sameSign() && !zero(quotient)));
        }
        return checked(signedFrom(remainder, left.negative() && !zero(remainder)));
    }
    case Shl:
        return shift(left, right, true);
    case Shr:
        return shift(left, right, false);
    case Amp:
        return Folded{Wide{left.low & right.low, left.high & right.high}};
    case KwBitOr:
        return Folded{Wide{left.low | right.low, left.high | right.high}};
    default:
        return Folded{Wide{left.low ^ right.low, left.high ^ right.high}};
    }
}

bool foldable(SyntaxKind operation)
{
    switch (operation)
    {
    case Plus:
    case Minus:
    case Star:
    case Slash:
    case Percent:
    case Shl:
    case Shr:
    case Amp:
    case KwBitOr:
    case KwBitXor:
        return true;
    default:
        return false;
    }
}

}

bool Wide::negative() const
{
    return (high & SIGN_BIT) != 0;
}

std::optional<uint64_t> Wide::magnitude() const
{
    const Magnitude size = magnitudeOf(*this);
    return size.high == 0 ? std::optional(size.low) : std::nullopt;
}

std::string Wide::text() const
{
    Magnitude rest = magnitudeOf(*this);
    std::string digits;
    do
    {
        Magnitude quotient;
        Magnitude remainder;
        divideMagnitudes(rest, Magnitude{10, 0}, quotient, remainder);
        digits.push_back(static_cast<char>('0' + remainder.low));
        rest = quotient;
    } while (!zero(rest));
    if (negative())
    {
        digits.push_back('-');
    }
    std::reverse(digits.begin(), digits.end());
    return digits;
}

bool Wide::fits(const IntegerRange& range) const
{
    const std::optional<uint64_t> size = magnitude();
    return range.wide || (size && *size <= (negative() ? range.negativeLimit : range.maximum));
}

bool literalExpression(const SyntaxNodeView& node)
{
    switch (node.kind())
    {
    case Literal:
        return node.token(Integer).has_value();
    case ParenExpr:
    case PrefixExpr:
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const bool signing = node.kind() == ParenExpr || node.hasToken(Minus) || node.hasToken(KwBitNot);
        return signing && parts.size() == 1 && literalExpression(parts.front());
    }
    case BinaryExpr:
        return literalOperands(node) == node.nodes().size();
    default:
        return false;
    }
}

size_t literalOperands(const SyntaxNodeView& node)
{
    if (node.kind() != BinaryExpr)
    {
        return 0;
    }
    const std::vector<SyntaxNodeView> operands = node.nodes();
    const std::vector<SyntaxToken> operators = node.tokens();
    size_t count = 0;
    while (count < operands.size() && (count == 0 || (count <= operators.size() && foldable(operators[count - 1].kind)))
        && literalExpression(operands[count]))
    {
        ++count;
    }
    return count;
}

Folded foldLiteral(const SyntaxNodeView& node)
{
    switch (node.kind())
    {
    case Literal:
    {
        const std::optional<SyntaxToken> token = node.token(Integer);
        const std::optional<uint64_t> value = token ? decodeInteger(token->text) : std::nullopt;
        return value ? Folded{Wide{*value, 0}} : failed(FoldError::TooWide);
    }
    case ParenExpr:
        return foldLiteral(node.nodes().front());
    case PrefixExpr:
    {
        const Folded operand = foldLiteral(node.nodes().front());
        if (operand.error != FoldError::None)
        {
            return operand;
        }
        if (node.hasToken(KwBitNot))
        {
            return Folded{invert(operand.value)};
        }
        const Wide result = negated(operand.value);
        const bool overflowed = operand.value.negative() && result.negative();
        return overflowed ? failed(FoldError::TooWide) : Folded{result};
    }
    default:
        return foldLiteral(node, node.nodes().size());
    }
}

Folded foldLiteral(const SyntaxNodeView& node, size_t operands)
{
    const std::vector<SyntaxNodeView> parts = node.nodes();
    const std::vector<SyntaxToken> operators = node.tokens();
    Folded result = foldLiteral(parts.front());
    for (size_t position = 1; position < operands && result.error == FoldError::None; ++position)
    {
        const Folded next = foldLiteral(parts[position]);
        result = next.error != FoldError::None ? next : combine(operators[position - 1].kind, result.value, next.value);
    }
    return result;
}

}
