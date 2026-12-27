#include "codegen/mangle.hpp"
#include "tests/test.hpp"

#include <string_view>
#include <utility>

namespace
{

using namespace splav;

constexpr std::pair<std::string_view, std::string_view> SYMBOLS[] = {
    {"main_1::f", "_S6_main_11_f"},
    {"a::b::c", "_S1_a1_b1_c"},
    {"ü", "_Su3_tda"},
    {"München", "_Su10_Mnchen_3ya"},
    {"почемужеонинеговорятпорусски", "_Su32_b1abfaaepdrnnbgefbadotcwatmq2g4l"},
    {"циклы::фиб", "_Su9_h1aed5b2au6_90an9a"},
    {"циклы::больший[Т = ц64]", "_Su9_h1aed5b2au32_64_zjc3d9agmx0fq7b59503ca91b1oib"},
    {"ядро.консоль::печать", "_Su21_d1amdhdbbln6ixa16568du10_80aj3aox6a"},
    {"_::𝔸б", "_S1__u8_90a7029u"},
};

}

SPLAV_TEST(manglesNames, "бэкенд: символы Punycode")
{
    for (const auto& [name, symbol] : SYMBOLS)
    {
        context.expectEqual(codegen::mangle(name), symbol, name);
    }
}
