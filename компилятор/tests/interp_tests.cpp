#include "interp/comptime.hpp"
#include "interp/interpreter.hpp"
#include "sema/checker.hpp"
#include "sema/names.hpp"
#include "sema/program.hpp"
#include "sema/report.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"
#include "tests/test.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace splav;

#ifdef _WIN32
constexpr const char* SEPARATOR = "\\";
#else
constexpr const char* SEPARATOR = "/";
#endif

struct Execution
{
    int code = 0;
    std::string output;
    std::string errors;
};

RunOptions capturing(Execution& execution, std::vector<std::string> arguments)
{
    RunOptions options;
    options.arguments = std::move(arguments);
    options.write = [&execution](bool error, std::string_view text)
    { (error ? execution.errors : execution.output) += text; };
    return options;
}

Execution runSource(test::Context& context, const std::string& source)
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    Module* module = program.loadSource(source, "проба");
    Execution execution;
    if (module == nullptr || !module->syntax.empty())
    {
        context.fail("проба не разбирается");
        return execution;
    }
    execution.code = runProgram(program, *module, capturing(execution, {"проба"}));
    return execution;
}

Execution runChecked(test::Context& context, const std::string& source)
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    Module* module = program.loadSource(source, "проба");
    Execution execution;
    if (module == nullptr || !module->syntax.empty())
    {
        context.fail("проба не разбирается");
        return execution;
    }
    std::vector<Report> reports = resolveNames(program, *module, Language::Russian, makeComptimeEvaluator);
    if (reports.empty())
    {
        reports = checkTypes(program, *module, Language::Russian, makeComptimeEvaluator);
    }
    for (const Report& report : reports)
    {
        context.fail("проверка: " + renderReport(report, module->source, Language::Russian));
    }
    execution.code = runProgram(program, *module, capturing(execution, {"проба"}));
    return execution;
}

Execution runPackage(test::Context& context, const std::filesystem::path& root, std::string_view package,
    std::vector<std::string> arguments)
{
    const std::filesystem::path entry = root / pathFromUtf8(package) / pathFromUtf8("вход.спл");
    Program program(findPackageRoot(entry), root / pathFromUtf8("библиотека"));
    Module* module = program.loadEntry(entry);
    Execution execution;
    if (module == nullptr)
    {
        context.fail("пакет не загружается");
        return execution;
    }
    execution.code = runProgram(program, *module, capturing(execution, std::move(arguments)));
    return execution;
}

void expectTests(test::Context& context, std::string_view file, size_t expected)
{
    const std::filesystem::path path = context.root() / pathFromUtf8(file);
    Program program(findPackageRoot(path), context.root() / pathFromUtf8("библиотека"));
    Module* module = program.loadEntry(path);
    if (module == nullptr)
    {
        context.fail("модуль не загружается");
        return;
    }
    Execution execution;
    const std::vector<TestOutcome> outcomes = runTests(program, *module, capturing(execution, {}));
    context.expectEqual(outcomes.size(), expected, std::string(file) + ": число тестов");
    for (const TestOutcome& outcome : outcomes)
    {
        context.expect(outcome.passed, outcome.name + ": " + outcome.message);
    }
}

SPLAV_TEST(printsAndExits, "интерпретатор: печать и код выхода")
{
    const Execution execution = runSource(context, R"(подключить ядро.консоль
подключить ядро.ос

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    изм сумма: ц64 = 0
    цикл число в 1..=10
    {
        сумма += число
    }
    попытка консоль.печать("сумма ", сумма)
    возврат Успех()
}
)");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.output, std::string("сумма 55\n"), "вывод");
}

SPLAV_TEST(overflowTraps, "интерпретатор: переполнение — ловушка с местом")
{
    const Execution execution = runSource(context, R"(функ вход()
{
    изм байт: н8 = 250
    цикл _ в 0..10
    {
        байт += 1
    }
}
)");
    context.expectEqual(execution.code, PANIC_EXIT_CODE, "код выхода");
    context.expectEqual(
        execution.errors, std::string("паника: переполнение `н8`: 255 + 1\n  в проба:6:14\n"), "сообщение паники");
}

SPLAV_TEST(operandsInWrittenOrder, "интерпретатор: операнды читаются в порядке записи")
{
    const Execution execution = runSource(context, R"(подключить ядро.консоль

функ поднять(х: &изм ц32) -> ц32
{
    *х = 100
    возврат 1
}

функ вход()
{
    изм х: ц32 = 1
    сумма = х + поднять(&изм х)
    изм у: ц32 = 1
    у += поднять(&изм у)
    изм нч: в64 = 0.0
    нч = нч / нч
    _ = консоль.печать(сумма, " ", у, " ", нч <= 1.0, " ", нч >= 1.0, " ", нч < 1.0, " ", нч != нч)
}
)");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.output, std::string("2 101 нет нет нет да\n"), "вывод");
}

SPLAV_TEST(arraysCopyByValue, "интерпретатор: массив копируется, срез разделяет память")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль

структ Ряд
{
    числа: [2]ц32
}

функ вход()
{
    изм массив = [2]ц32{1, 2}
    копия = массив
    изм ряд = Ряд{числа: массив}
    другой = ряд
    изм срез = массив[..]
    массив[0] = 10
    ряд.числа[1] = 20
    _ = консоль.печать(копия[0], " ", срез[0], " ", другой.числа[1], " ", ряд.числа[1])
}
)");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("1 10 2 20\n"), "вывод");
}

SPLAV_TEST(zeroValuesFollowTypes, "интерпретатор: нулевые значения по типу")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль

структ Точка
{
    х: ц32
    видна: бул
    имя: стр
}

функ вход()
{
    изм точка: Точка
    изм ряд: [2]Точка
    регион
    {
        срез = Регион.выделитьСрез(Точка, 2)
        _ = консоль.печать(точка.х, " ", точка.видна, " [", точка.имя, "] ", ряд[1].х, " ", срез[1].х)
    }
}
)");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("0 нет [] 0 0\n"), "вывод");
}

SPLAV_TEST(loopsOverHiddenCopy, "интерпретатор: `цикл` обходит скрытую копию источника и знает `итер`")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль

структ Счётчик
{
    от: ц32
    до: ц32
}

функ Счётчик.след(&изм сам) -> ?ц32
{
    если сам.от >= сам.до
    {
        возврат Ничего
    }
    сам.от += 1
    возврат Есть(сам.от)
}

структ Границы
{
    до: ц32
}

функ Границы.итер(&сам) -> Счётчик
{
    возврат Счётчик{от: 0, до: сам.до}
}

функ вход()
{
    счёт = Счётчик{от: 0, до: 2}
    цикл х в счёт
    {
        _ = консоль.печать(х)
    }
    цикл х в (Границы{до: 2})
    {
        _ = консоль.печать(счёт.от, " ", х)
    }
}
)");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("1\n2\n0 1\n0 2\n"), "вывод");
}

SPLAV_TEST(keepsPlaceTypeOnAssignment, "интерпретатор: присваивание сохраняет ширину числа и оборачивает в `?Т`")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль

структ С
{
    п: ?ц8
}

функ заменить(компил Т: тип, место: &изм ?Т, значение: Т)
{
    *место = значение
}

функ вход()
{
    изм х: ц8 = 0
    х = 100
    пара: (ц8, н8) = (100, 200)
    (а, б) = пара
    изм с = С{п: Ничего}
    с.п = 100
    изм м = [1]?ц8{Ничего}
    м[0] = 5
    изм ш: ?ц64 = Ничего
    заменить(ц64, &изм ш, 7)
    изм дробь: ?в32 = Ничего
    дробь = 1.5
    _ = консоль.печать(х +% 100, " ", а +% 100, " ", б +% 100, " ", с.п == Есть(100), " ", м[0] == Есть(5))
    _ = консоль.печать(ш == Есть(7), " ", дробь == Есть(1.5))
}
)");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("-56 -56 44 да да\nда да\n"), "вывод");
}

SPLAV_TEST(keepsLoopConditionBinding, "интерпретатор: привязка `это` из условия `цикл` видна в теле")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль

функ вход()
{
    изм остаток: ?ц32 = 3
    цикл остаток это Есть(значение)
    {
        _ = консоль.печать(значение)
        если значение == 1
        {
            прервать
        }
        остаток = значение - 1
    }
}
)");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("3\n2\n1\n"), "вывод");
}

SPLAV_TEST(usesOwnComparisons, "интерпретатор: пользовательские `равно` и `сравнить` на любой глубине")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль

структ ПоМодулю
{
    х: ц32
}

функ ПоМодулю.равно(&сам, другое: &ПоМодулю) -> бул
{
    возврат сам.х % 10 == другое.х % 10
}

функ ПоМодулю.сравнить(&сам, другое: &ПоМодулю) -> Порядок
{
    если сам.х % 10 < другое.х % 10
    {
        возврат Меньше
    }
    если сам.х % 10 > другое.х % 10
    {
        возврат Больше
    }
    возврат Равно
}

реализ Равенство для ПоМодулю

реализ Сравнение для ПоМодулю

структ Пара
{
    а: ц32
    б: стр
}

реализ Равенство для Пара

реализ Сравнение для Пара

функ вход()
{
    а = ПоМодулю{х: 1}
    б = ПоМодулю{х: 11}
    ряд = [2]ПоМодулю{а, б}
    _ = консоль.печать(а == б, " ", а < б, " ", (а, 1) == (б, 1), " ", ПоМодулю{х: 21} в ряд, " ", ПоМодулю{х: 19} < ПоМодулю{х: 20})
    п = Пара{а: 1, б: "я"}
    р = Пара{а: 1, б: "а"}
    _ = консоль.печать(п.равно(&р), " ", п.сравнить(&р) это Больше, " ", -Вектор(ц32, 2){1, -2})
}
)");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("да нет да да нет\nнет да Вектор(-1, 2)\n"), "вывод");
}

SPLAV_TEST(sizesErasedPointersAsTwoWords, "интерпретатор: `компил_инфо` считает `*дин` и `Уник(дин)` за два слова")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль

откр типаж Ф
{
    функ площадь(&сам) -> ц64
}

структ Держатель
{
    коробка: Уник(дин Ф)
    ссылка: *дин Ф
    тонкий: *ц32
}

функ вход()
{
    выбор компил_инфо(Держатель)
    {
        ИнфоТипа.Структура(инфо) =>
        {
            _ = консоль.печать(инфо.размер, " ", инфо.поля[1].смещение, " ", инфо.поля[2].смещение)
        }
        _ => {}
    }
}
)");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("40 16 32\n"), "вывод");
}

SPLAV_TEST(wrappingAndChecked, "интерпретатор: заворачивание и проверяемая арифметика")
{
    const Execution execution = runSource(context, R"(подключить ядро.консоль
подключить ядро.ос

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    байт: н8 = 250
    завёрнуто = байт +% 10
    проверено: ?н8 = байт +? 10
    попытка консоль.печать(завёрнуто, " ", проверено это Ничего, " ", (байт как ц32) - 300)
    возврат Успех()
}
)");
    context.expectEqual(execution.output, std::string("4 да -50\n"), "вывод");
}

SPLAV_TEST(controlFlowAndPatterns, "интерпретатор: метки, `отложить`, образцы и `?Т`")
{
    const Execution execution = runSource(context, R"(подключить ядро.консоль
подключить ядро.ос
подключить ядро.текст

структ Точка
{
    х: ц32
    у: ц32
}

переч Фигура
{
    Круг(радиус: ц32)
    Отрезок(Точка, Точка)
    Пусто
}

функ Фигура.вид(&сам) требует Регион -> стр
{
    возврат выбор сам
    {
        Круг(р) если р > 10       => "большой круг"
        Круг(_)                   => "круг"
        Отрезок(а, Точка{ х, у }) => текст.формат("отрезок до {},{} от {}", х, у, а.х)
        Пусто                     => "пусто"
    }
}

функ половина(число: ц32) -> ?ц32
{
    если число % 2 != 0
    {
        возврат Ничего
    }
    возврат число / 2
}

функ четверть(число: ц32) -> ?ц32
{
    половинка = попытка половина(число)
    возврат половина(половинка)
}

функ сдвинуть(точка: &изм Точка)
{
    точка.х += 1
}

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    изм найдено: ц32 = 0
    внешний: цикл а в 0..10
    {
        цикл б в 0..10
        {
            если б > а
            {
                продолжить внешний
            }
            если а * б == 12
            {
                найдено = а * 10 + б
                прервать внешний
            }
        }
    }
    изм точка = Точка{ х: 1, у: 2 }
    сдвинуть(&изм точка)
    (левое, правое) = (точка.х, точка.у)
    регион
    {
        попытка консоль.печать(найдено, " ", левое, правое)
        попытка консоль.печать(Круг(3).вид(), "; ", Круг(30).вид(), "; ", Отрезок(Точка{ х: 0, у: 0 }, точка).вид())
        попытка консоль.печать(четверть(12) это Есть(3), " ", четверть(6) это Ничего)
        строка = "е\u{301}ж👨‍👩‍👧!"
        попытка консоль.печать(строка.графемы().количество(), " ", строка.срез(0..4))
        цикл символ в 'а'..='в'
        {
            отложить консоль.печать("после ", символ)
            попытка консоль.печать("до ", символ)
        }
    }
    возврат Успех()
}
)");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output,
        std::string("43 22\nкруг; большой круг; отрезок до 2,2 от 0\nда да\n4 е́\n"
                    "до а\nпосле а\nдо б\nпосле б\nдо в\nпосле в\n"),
        "вывод");
}

SPLAV_TEST(specClosures, "интерпретатор: замыкания из §12.2")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль
подключить ядро.ос

функ сумма(значения: []н32, отбор: &функ(н32) -> бул) -> н64
{
    изм накоплено: н64 = 0
    цикл значение в значения
    {
        если отбор(значение)
        {
            накоплено += значение как н64
        }
    }
    возврат накоплено
}

функ суммаБольших(значения: []н32, порог: н32) -> н64
{
    возврат сумма(значения, функ(х: н32) => х > порог)
}

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    числа = [_]н32{ 1, 5, 10, 20 }
    изм счётчик: ц32 = 0
    увеличить = функ()
    {
        счётчик += 1
    }
    увеличить()
    увеличить()
    снимок = функ[копия]() => счётчик
    счётчик += 10
    попытка консоль.печать(суммаБольших(числа[..], 4), " ", счётчик, " ", снимок())
    возврат Успех()
}
)");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("35 12 2\n"), "вывод");
}

SPLAV_TEST(specComptime, "интерпретатор: обобщения и `компил` из §12.5")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль
подключить ядро.ос

функ Пара(компил Л: тип, компил П: тип) -> тип
{
    возврат структ
    {
        левый: Л
        правый: П
    }
}

функ поменять(компил Л: тип, компил П: тип, пара: Пара(Л, П)) -> Пара(П, Л)
{
    возврат Пара(П, Л){ левый: пара.правый, правый: пара.левый }
}

функ таблицаКвадратов(размер: разм) требует Регион -> Массив(н32)
{
    изм таблица = Массив(н32).новый()
    цикл число в 0..размер
    {
        таблица.добавить((число * число) как н32)
    }
    возврат таблица
}

конст КВАДРАТЫ = таблицаКвадратов(16)

функ наибольшее(компил Т: тип, а: Т, б: Т) -> Т
{
    если а > б
    {
        возврат а
    }
    возврат б
}

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    пара = Пара(ц32, стр){ левый: 7, правый: "семь" }
    обратная = поменять(ц32, стр, пара)
    попытка консоль.печать(обратная.левый, " ", обратная.правый, " ", Пара(ц32, стр) == Пара(ц32, стр), " ",
        Пара(ц32, стр) == Пара(стр, ц32))
    попытка консоль.печать(наибольшее(3, 9), " ", наибольшее(ц64, -1, -5), " ", компил КВАДРАТЫ[12])
    попытка напечататьРазделитель()
    возврат Успех()
}

функ разделительПути() -> сим
{
    компил если компил_цель().ос == Ос.Windows
    {
        возврат '\\'
    }
    возврат '/'
}

функ напечататьРазделитель() -> Итог(пусто, ос.ОшибкаВвода)
{
    возврат консоль.печать(разделительПути())
}
)");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("семь 7 да нет\n9 -1 144\n") + SEPARATOR + "\n", "вывод");
}

SPLAV_TEST(specTraits, "интерпретатор: типажи, `дин` и `Уник` из §12.3")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль
подключить ядро.ос

откр типаж Чтение
{
    функ читать(&изм сам, буфер: []изм н8) -> Итог(разм, ос.ОшибкаВвода)
}

структ Источник
{
    данные: стр
    позиция: разм
}

функ Источник.читать(&изм сам, буфер: []изм н8) -> Итог(разм, ос.ОшибкаВвода)
{
    байты = сам.данные.байты()
    изм прочитано: разм = 0
    цикл прочитано < буфер.длина и сам.позиция < байты.длина
    {
        буфер[прочитано] = байты[сам.позиция]
        прочитано += 1
        сам.позиция += 1
    }
    возврат Успех(прочитано)
}

реализ Чтение для Источник

функ прочитатьВсё(источник: &изм дин Чтение, буфер: []изм н8) -> Итог(разм, ос.ОшибкаВвода)
{
    изм всего: разм = 0
    цикл
    {
        прочитано = попытка источник.читать(буфер[всего..])
        если прочитано == 0
        {
            возврат Успех(всего)
        }
        всего += прочитано
    }
}

структ Точка
{
    х: ц32
    у: ц32
}

реализ Равенство для Точка

реализ Сравнение для Точка

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    изм источник = Источник{ данные: "привет", позиция: 0 }
    изм буфер: [64]н8
    всего = попытка прочитатьВсё(&изм источник, буфер[..])
    изм коробка = Уник.новый(Источник{ данные: "ab", позиция: 0 })
    изм малый: [1]н8
    первый = попытка коробка.читать(малый[..])
    коробка.освободить()
    попытка консоль.печать(всего, " ", первый, " ", малый[0])
    попытка консоль.печать(Точка{ х: 1, у: 2 } < Точка{ х: 1, у: 3 }, " ", Точка{ х: 2, у: 0 } == Точка{ х: 2, у: 0 })
    возврат Успех()
}
)");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("12 1 97\nда да\n"), "вывод");
}

SPLAV_TEST(specOperators, "интерпретатор: операторы через типажи и векторы из §12.6")
{
    const Execution execution = runChecked(context, R"(подключить ядро.консоль
подключить ядро.ос

структ Комплекс
{
    вещ: в64
    мним: в64
}

функ Комплекс.сложить(сам, другое: Комплекс) -> Комплекс
{
    возврат Комплекс{ вещ: сам.вещ + другое.вещ, мним: сам.мним + другое.мним }
}

реализ Сложение для Комплекс

конст Век3 = Вектор(в32, 3)

структ Матрица3
{
    строки: [3]Век3
}

функ скалярное(а: Век3, б: Век3) -> в32
{
    возврат а.х * б.х + а.у * б.у + а.з * б.з
}

реализ Умножение(Век3, Век3) для Матрица3
{
    функ умножить(сам, вектор: Век3) -> Век3
    {
        возврат Век3{
            скалярное(сам.строки[0], вектор),
            скалярное(сам.строки[1], вектор),
            скалярное(сам.строки[2], вектор),
        }
    }
}

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    с = Комплекс{ вещ: 1.0, мним: 2.0 } + Комплекс{ вещ: 0.5, мним: -1.0 }
    м = Матрица3{ строки: [3]Век3{ Век3{ 1.0, 0.0, 0.0 }, Век3{ 0.0, 2.0, 0.0 }, Век3{ 0.0, 0.0, 3.0 } } }
    р = м * Век3{ 1.0, 1.0, 1.0 }
    попытка консоль.печать(с.вещ, " ", с.мним, " ", р.х, " ", р.у, " ", р.з)
    возврат Успех()
}
)");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output, std::string("1.5 1 1 2 3\n"), "вывод");
}

SPLAV_TEST(specReflection, "интерпретатор: `компил_инфо`, раскладка и `цикл компил`")
{
    const Execution execution = runChecked(context, R"src(подключить ядро.консоль
подключить ядро.ос
подключить ядро.текст

структ Точка
{
    х: ц32
    у: н8
    имя: стр
}

[Плотный]
структ Плотная
{
    флаг: бул
    число: ц64
    код: н16
}

переч Фигура
{
    Круг(радиус: в64)
    Отрезок(ц32, ц32)
    Ничто
}

функ Пара(компил Л: тип, компил П: тип) -> тип
{
    возврат структ
    {
        левый: Л
        правый: П
    }
}

функ описать(компил Т: тип) требует Регион -> стр
{
    изм выход = текст.Построитель.новый()
    выбор компил_инфо(Т)
    {
        Структура(инфо) =>
        {
            выход.добавить(текст.формат("{} {}/{}:", инфо.имя, инфо.размер, инфо.выравнивание))
            цикл компил поле в инфо.поля
            {
                выход.добавить(текст.формат(" {}@{}:{}", поле.имя, поле.смещение, поле.тип))
            }
        }
        Перечисление(инфо) =>
        {
            выход.добавить(текст.формат("{} {}/{}:", инфо.имя, инфо.размер, инфо.выравнивание))
            цикл компил вариант в инфо.варианты
            {
                выход.добавить(текст.формат(" {}#{}", вариант.имя, вариант.номер))
                цикл компил поле в вариант.нагрузка
                {
                    выход.добавить(текст.формат("({}@{}:{})", поле.имя, поле.смещение, поле.тип))
                }
            }
        }
        Целое(знаковое, битов) => выход.добавить(текст.формат("целое {} {}", знаковое, битов))
        Срез(элемент, изменяемый) => выход.добавить(текст.формат("срез {} {}", элемент, изменяемый))
        Опция(значение) => выход.добавить(текст.формат("опция {}", значение))
        _ => выход.добавить("другое")
    }
    возврат выход.готово()
}

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    регион
    {
        попытка консоль.печать(описать(Точка))
        попытка консоль.печать(описать(Плотная))
        попытка консоль.печать(описать(Фигура))
        попытка консоль.печать(описать(Пара(ц32, стр)))
        попытка консоль.печать(описать(н16))
        попытка консоль.печать(описать([]изм н8))
        попытка консоль.печать(описать(?&Точка))
        попытка консоль.печать(описать(?Точка))
        попытка консоль.печать(описать([4]ц16))
    }
    возврат Успех()
}
)src");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output,
        std::string(
            "Точка 24/8: х@0:ц32 у@4:н8 имя@8:стр\nПлотная 16/8: флаг@10:бул число@0:ц64 код@8:н16\nФигура 16/8: "
            "Круг#0(радиус@8:в64) Отрезок#1(@8:ц32)(@12:ц32) Ничто#2\nПара(ц32, стр) 24/8: левый@0:ц32 "
            "правый@8:стр\nцелое нет 16\nсрез н8 да\nопция &Точка\nопция Точка\nдругое\n"),
        "вывод");
}

SPLAV_TEST(errorEntryExitsWithOne, "интерпретатор: `Ошибка` из `вход` — код 1 без вывода")
{
    const Execution execution = runSource(context, R"(переч Сбой
{
    Всегда
}

функ вход() -> Итог(пусто, Сбой)
{
    возврат Ошибка(Всегда)
}
)");
    context.expectEqual(execution.code, FAILURE_EXIT_CODE, "код выхода");
    context.expectEqual(execution.output + execution.errors, std::string(), "вывод");
}

SPLAV_TEST(jsonCorpusRuns, "интерпретатор: корпус json проверяет документ")
{
    const std::filesystem::path document =
        std::filesystem::temp_directory_path() / pathFromUtf8("сплав-проба-json.json");
    writeFile(document, R"({"имя": "Сплав", "версии": [1, 2.5, -0.5], "вложено": {"а": null, "б": true}})");
    const Execution valid =
        runPackage(context, context.root(), "корпус/json", {"проверить-json", utf8FromPath(document)});
    context.expectEqual(valid.code, 0, "код выхода для корректного документа");
    context.expectEqual(valid.output, std::string("корректный JSON, значений: 9\n"), "вывод");
    writeFile(document, "{\n  \"ключ\": [1, 2,,]\n}");
    const Execution broken =
        runPackage(context, context.root(), "корпус/json", {"проверить-json", utf8FromPath(document)});
    context.expectEqual(broken.code, FAILURE_EXIT_CODE, "код выхода для испорченного документа");
    context.expectEqual(broken.errors, std::string("2:17: неожиданный символ\n"), "сообщение");
    std::filesystem::remove(document);
}

SPLAV_TEST(jsonCorpusTests, "интерпретатор: тесты корпуса json")
{
    expectTests(context, "корпус/json/json.спл", 7);
}

SPLAV_TEST(ecsCorpusRuns, "интерпретатор: корпус ecs проигрывает 600 кадров")
{
    const std::filesystem::path previous = std::filesystem::current_path();
    const std::filesystem::path root = std::filesystem::absolute(context.root());
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / pathFromUtf8("сплав-проба-ecs");
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    const Execution execution = runPackage(context, root, "корпус/ecs", {"ecs"});
    const std::optional<std::string> frames = readFile(directory / pathFromUtf8("кадры.txt"));
    std::filesystem::current_path(previous);
    std::filesystem::remove_all(directory);
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string("счёт: 16\nпоследняя запись: кадр 540, записей 10\n"), "журнал");
    context.expect(frames.has_value() && frames->starts_with("кадр 0: врагов 64, пуль 1, здоровье 192, счёт 0\n"),
        "первая строка кадров");
    context.expect(frames.has_value() && frames->ends_with("кадр 540: врагов 49, пуль 8, здоровье 145, счёт 15\n"),
        "последняя строка кадров");
}

SPLAV_TEST(ecsCorpusTests, "интерпретатор: тесты корпуса ecs")
{
    expectTests(context, "корпус/ecs/ecs.спл", 3);
}
}

SPLAV_TEST(reflectsRecursiveTypes, "интерпретатор: `компил_инфо` на самоссылке и взаимной рекурсии конечен")
{
    const Execution execution = runChecked(context, R"src(подключить ядро.консоль
подключить ядро.ос
подключить ядро.текст

структ Узел
{
    значение: ц32
    следующий: ?&Узел
}

структ Лес
{
    деревья: []Дерево
}

структ Дерево
{
    лес: &Лес
    корень: ?*Узел
}

функ показать(компил Т: тип) требует Регион -> Итог(пусто, ос.ОшибкаВвода)
{
    выбор компил_инфо(Т)
    {
        ИнфоТипа.Структура(структура) =>
        {
            попытка консоль.печать(текст.формат("{} {}", структура.имя, структура.размер))
            цикл компил поле в структура.поля
            {
                попытка консоль.печать(текст.формат(" {}@{}", поле.имя, поле.смещение))
            }
        }
        _ => {}
    }
    возврат Успех()
}

функ вход() требует Регион -> Итог(пусто, ос.ОшибкаВвода)
{
    попытка показать(Узел)
    попытка показать(Лес)
    попытка показать(Дерево)
    возврат Успех()
}
)src");
    context.expectEqual(execution.code, 0, "код выхода");
    context.expectEqual(execution.errors, std::string(), "ошибки");
    context.expectEqual(execution.output,
        std::string("Узел 16\n значение@0\n следующий@8\nЛес 16\n деревья@0\nДерево 24\n лес@0\n корень@8\n"),
        "имена, размеры и смещения");
}
