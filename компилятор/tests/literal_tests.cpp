#include "sema/literal_fold.hpp"
#include "syntax/parser.hpp"
#include "tests/test.hpp"

#include <string>
#include <string_view>

namespace
{

using namespace splav;

constexpr std::pair<std::string_view, std::string_view> VALUES[] = {
    {"(1 << 64) - 1", "18446744073709551615"},
    {"1 << 126", "85070591730234615865843651857942052864"},
    {"-(1 << 126) - (1 << 126)", "-170141183460469231731687303715884105728"},
    {"10_000_000_000_000_000_000 * 10_000_000_000", "100000000000000000000000000000"},
    {"(10_000_000_000 * 10_000_000_000) / 7", "14285714285714285714"},
    {"-7 / 2", "-3"},
    {"-7 % 2", "-1"},
    {"7 % -2", "1"},
    {"-16 >> 2", "-4"},
    {"-1 >> 200", "-1"},
    {"0 << 1000", "0"},
    {"бит_не 0", "-1"},
    {"6 & 3 бит_или 8", "10"},
    {"2 + 3 * 4 - (5 бит_искл 1)", "10"},
};

constexpr std::pair<std::string_view, FoldError> FAILURES[] = {
    {"1 / 0", FoldError::DivisionByZero},
    {"1 % (2 - 2)", FoldError::DivisionByZero},
    {"1 << -1", FoldError::NegativeShift},
    {"1 << 127", FoldError::TooWide},
    {"18_446_744_073_709_551_615 * 18_446_744_073_709_551_615", FoldError::TooWide},
    {"18_446_744_073_709_551_616", FoldError::TooWide},
};

SyntaxNodeView initializer(const Parse& parsed)
{
    const SyntaxNodeView root(parsed.root.get(), 0);
    return root.nodes().front().nodes().back();
}

}

SPLAV_TEST(foldsLiterals, "литералы: свёртка в 128 битах")
{
    for (const auto& [source, expected] : VALUES)
    {
        const Parse parsed = parse("конст К = " + std::string(source) + "\n", ParseMode::Module);
        const SyntaxNodeView expression = initializer(parsed);
        context.expect(literalExpression(expression), std::string(source) + ": выражение из литералов");
        const Folded folded = foldLiteral(expression);
        context.expect(folded.error == FoldError::None, std::string(source) + ": вычисляется");
        context.expectEqual(folded.value.text(), expected, source);
    }
    for (const auto& [source, expected] : FAILURES)
    {
        const Parse parsed = parse("конст К = " + std::string(source) + "\n", ParseMode::Module);
        context.expect(foldLiteral(initializer(parsed)).error == expected, std::string(source) + ": причина отказа");
    }
}

SPLAV_TEST(recognisesLiteralPrefix, "литералы: префикс цепочки и непостоянные операции")
{
    const Parse chain = parse("конст К = 300 - 200 + х\n", ParseMode::Module);
    context.expectEqual(literalOperands(initializer(chain)), size_t{2}, "префикс до имени");
    context.expect(!literalExpression(initializer(chain)), "цепочка с именем не из литералов");
    const Parse wrapping = parse("конст К = 1 + 2 +% 3\n", ParseMode::Module);
    context.expectEqual(literalOperands(initializer(wrapping)), size_t{2}, "префикс до заворачивающей операции");
}
