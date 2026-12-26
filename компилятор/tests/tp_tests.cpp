#include "interp/comptime.hpp"
#include "interp/interpreter.hpp"
#include "sema/checker.hpp"
#include "sema/memory/check.hpp"
#include "sema/names.hpp"
#include "sema/program.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"
#include "tests/test.hpp"
#include "tp/builder.hpp"
#include "tp/dump.hpp"
#include "tp/limits.hpp"
#include "tp/validator.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace splav;

constexpr std::string_view PACKAGES[] = {"json", "эхо", "частицы", "ecs", "сжать"};
constexpr std::string_view TWIN_DIRECTORIES[] = {"корпус/злые", "корпус/злые-типы", "корпус/злые-имена"};
constexpr std::string_view BROKEN_DIRECTORY = "корпус/злые-типы";
constexpr std::string_view GOLDEN_DIRECTORY = "корпус/тп";
constexpr std::string_view TWIN_SUFFIX = ".верно.спл";
constexpr std::string_view GOLDEN_EXTENSION = ".тп";

constexpr std::string_view LAID_OUT[] = {"Точка", "Плотная", "Упакованная", "Линия", "Враг", "Фигура", "Вложенная"};

constexpr std::string_view LAYOUT_PROGRAM = R"(подключить ядро.консоль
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

[Упакованный]
структ Упакованная
{
    флаг: бул
    число: ц64
}

[Выравнивание(64)]
структ Линия
{
    счётчик: н32
    [Выравнивание(16)]
    метка: н8
}

набор Враг
{
    жизнь: н8
    позиция: ц64
}

переч Фигура
{
    Круг(радиус: в64)
    Отрезок(ц32, ц32)
    Ничто
}

структ Вложенная
{
    первая: ?ц32
    вторая: ?&Точка
    третья: (н8, ц64)
    четвёртая: [3]н16
    пятая: Фигура
    шестая: []н8
    седьмая: Вектор(в32, 3)
}

функ использовать(а: Точка, б: Плотная, г: Упакованная, д: Линия, е: Враг, ж: Фигура, з: Вложенная)
{
}

функ описать(компил Т: тип) требует Регион -> стр
{
    изм выход = текст.Построитель.новый()
    выбор компил_инфо(Т)
    {
        Структура(инфо) =>
        {
            выход.добавить(текст.формат("{}/{}:", инфо.размер, инфо.выравнивание))
            цикл компил поле в инфо.поля
            {
                выход.добавить(текст.формат(" {}", поле.смещение))
            }
        }
        Набор(инфо) =>
        {
            выход.добавить(текст.формат("{}/{}:", инфо.размер, инфо.выравнивание))
            цикл компил поле в инфо.поля
            {
                выход.добавить(текст.формат(" {}", поле.смещение))
            }
        }
        Перечисление(инфо) =>
        {
            выход.добавить(текст.формат("{}/{}:", инфо.размер, инфо.выравнивание))
            цикл компил вариант в инфо.варианты
            {
                цикл компил поле в вариант.нагрузка
                {
                    выход.добавить(текст.формат(" {}", поле.смещение))
                }
            }
        }
        _ => {}
    }
    возврат выход.готово()
}

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    регион
    {
        попытка консоль.печать(описать(Точка))
        попытка консоль.печать(описать(Плотная))
        попытка консоль.печать(описать(Упакованная))
        попытка консоль.печать(описать(Линия))
        попытка консоль.печать(описать(Враг))
        попытка консоль.печать(описать(Фигура))
        попытка консоль.печать(описать(Вложенная))
    }
    возврат Успех()
}
)";

constexpr std::string_view LIMITED_PROGRAM = R"(подключить ядро.консоль
подключить ядро.ос

структ Пара
{
    а: ц32
    б: ц32
}

[Символ("принять")]
внеш "C" функ принять(пара: Пара)

функ раз() -> ц32
{
    возврат 1
}

функ два() -> ц32
{
    _ = консоль.печать("два")
    возврат 2
}

функ вход() -> Итог(пусто, ос.ОшибкаВвода)
{
    широкое: ц128 = 1
    _ = широкое
    опасно принять(Пара{ а: 1, б: 2 })
    _ = вместе(раз(), раз())
    _ = вместе(раз(), два())
    возврат Успех()
}
)";

std::string laidOut(const tp::TypeEntry& entry)
{
    std::string text = std::to_string(entry.layout.size) + "/" + std::to_string(entry.layout.align) + ":";
    for (const tp::Field& field : entry.fields)
    {
        text += " " + std::to_string(field.offset);
    }
    for (const tp::Variant& variant : entry.variants)
    {
        for (const uint64_t offset : variant.offsets)
        {
            text += " " + std::to_string(offset);
        }
    }
    return text + "\n";
}

tp::Program typed(const std::filesystem::path& root, const std::filesystem::path& file)
{
    const auto program = std::make_shared<Program>(findPackageRoot(file), root / pathFromUtf8("библиотека"));
    Module* entry = program->loadEntry(file);
    return entry == nullptr ? tp::Program{} : tp::build(program, *entry, makeComptimeEvaluator);
}

std::string violationsText(const tp::Program& program)
{
    std::string text;
    for (const tp::Violation& violation : tp::validate(program))
    {
        text += violation.function + ": " + violation.message + "\n";
    }
    return text;
}

std::string diagnosticsText(const std::filesystem::path& root, const std::filesystem::path& file)
{
    Program program(findPackageRoot(file), root / pathFromUtf8("библиотека"));
    Module* entry = program.loadEntry(file);
    if (entry == nullptr)
    {
        return "не читается";
    }
    std::vector<Report> reports = resolveNames(program, *entry, Language::Russian, makeComptimeEvaluator);
    if (reports.empty())
    {
        reports = checkTypes(program, *entry, Language::Russian, makeComptimeEvaluator);
    }
    if (reports.empty())
    {
        reports = memory::checkMemory(
            program, *entry, root / pathFromUtf8("модель/заголовки"), Language::Russian, makeComptimeEvaluator);
    }
    std::string text;
    for (const Report& report : reports)
    {
        text += renderReport(report, entry->source, Language::Russian) + "\n";
    }
    return text;
}

std::vector<std::filesystem::path> sources(const std::filesystem::path& directory)
{
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
    {
        if (utf8FromPath(entry.path().extension()) == ".спл")
        {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

}

SPLAV_TEST(typesCorpusPackages, "тп: корпус проходит строгий валидатор, а дамп детерминирован")
{
    for (const std::string_view package : PACKAGES)
    {
        const std::filesystem::path file =
            context.root() / pathFromUtf8("корпус") / pathFromUtf8(package) / pathFromUtf8("вход.спл");
        const tp::Program first = typed(context.root(), file);
        const tp::Program second = typed(context.root(), file);
        context.expect(!first.functions.empty(), std::string(package) + ": ТП не пуста");
        context.expectEqual(violationsText(first), std::string(), std::string(package) + ": валидатор");
        context.expect(tp::dump(first) == tp::dump(second), std::string(package) + ": дамп детерминирован");
    }
}

SPLAV_TEST(typesFixedTwins, "тп: исправленные двойники злых примеров проходят валидатор")
{
    for (const std::string_view directory : TWIN_DIRECTORIES)
    {
        for (const std::filesystem::path& file : sources(context.root() / pathFromUtf8(directory)))
        {
            const std::string name = utf8FromPath(file.filename());
            if (name.ends_with(TWIN_SUFFIX))
            {
                context.expectEqual(violationsText(typed(context.root(), file)), std::string(), name);
            }
        }
    }
}

SPLAV_TEST(typesBrokenPrograms, "тп: строится на коде с ошибками типов, а валидатор его не пропускает")
{
    size_t rejected = 0;
    for (const std::filesystem::path& file : sources(context.root() / pathFromUtf8(BROKEN_DIRECTORY)))
    {
        if (!utf8FromPath(file.filename()).ends_with(TWIN_SUFFIX))
        {
            rejected += tp::validate(typed(context.root(), file)).empty() ? 0 : 1;
        }
    }
    context.expect(rejected > 0, "валидатор отвергает ошибочные программы");
}

SPLAV_TEST(dumpsGoldenPrograms, "тп: эталонный дамп с явными приведениями и очисткой на выходах")
{
    size_t examples = 0;
    for (const std::filesystem::path& file : sources(context.root() / pathFromUtf8(GOLDEN_DIRECTORY)))
    {
        std::filesystem::path golden = file;
        golden.replace_extension(pathFromUtf8(GOLDEN_EXTENSION));
        const std::optional<std::string> expected = readFile(golden);
        context.expect(expected.has_value(), "есть эталон .тп");
        const tp::Program program = typed(context.root(), file);
        context.expectEqual(diagnosticsText(context.root(), file), std::string(), "диагностики эталона");
        context.expectEqual(violationsText(program), std::string(), "валидатор");
        context.expectEqual(tp::dump(program), expected.value_or(""), utf8FromPath(file.filename()));
        ++examples;
    }
    context.expect(examples > 0, "есть эталонные программы");
}

SPLAV_TEST(laysOutLikeReflection, "тп: раскладка типов совпадает с `компил_инфо` интерпретатора")
{
    const auto program = std::make_shared<Program>(context.root(), context.root() / pathFromUtf8("библиотека"));
    Module* entry = program->loadSource(std::string(LAYOUT_PROGRAM), "проба");
    context.expect(entry != nullptr && entry->syntax.empty(), "проба разбирается");
    if (entry == nullptr || !entry->syntax.empty())
    {
        return;
    }
    std::vector<Report> reports = resolveNames(*program, *entry, Language::Russian, makeComptimeEvaluator);
    if (reports.empty())
    {
        reports = checkTypes(*program, *entry, Language::Russian, makeComptimeEvaluator);
    }
    for (const Report& report : reports)
    {
        context.fail(renderReport(report, entry->source, Language::Russian));
    }
    const tp::Program built = tp::build(program, *entry, makeComptimeEvaluator);
    std::string expected;
    for (const std::string_view name : LAID_OUT)
    {
        const std::string suffix = "." + std::string(name);
        for (const tp::TypeEntry& type : built.types)
        {
            expected += type.name.ends_with(suffix) ? laidOut(type) : std::string();
        }
    }
    std::string printed;
    RunOptions options;
    options.arguments = {"проба"};
    options.write = [&printed](bool error, std::string_view text) { printed += error ? "" : text; };
    context.expectEqual(runProgram(*program, *entry, options), 0, "код выхода");
    context.expectEqual(printed, expected, "размеры, выравнивания и смещения");
    context.expectEqual(
        static_cast<size_t>(std::count(expected.begin(), expected.end(), '\n')), std::size(LAID_OUT), "все типы");
}

SPLAV_TEST(reportsUnsupported, "тп: неподдерживаемое бэкендом названо, а корпус json и ecs проходит")
{
    const auto program = std::make_shared<Program>(context.root(), context.root() / pathFromUtf8("библиотека"));
    Module* entry = program->loadSource(std::string(LIMITED_PROGRAM), "проба");
    context.expect(entry != nullptr && entry->syntax.empty(), "проба разбирается");
    if (entry == nullptr || !entry->syntax.empty())
    {
        return;
    }
    std::string messages;
    for (const tp::Violation& limit : tp::unsupported(tp::build(program, *entry, makeComptimeEvaluator)))
    {
        messages += std::to_string(positionAt(entry->source, limit.offset).line) + " " + limit.message + "\n";
    }
    context.expectEqual(messages,
        std::string("26 `ц128` и `н128` пока не поддерживаются\n"
                    "28 `внеш` со структурой по значению появится на этапе 5\n"
                    "30 `вместе` с точками приостановки появится с рантаймом (этап 6)\n"),
        "отказы");
    for (const std::string_view package : {"json", "ecs"})
    {
        const std::filesystem::path file =
            context.root() / pathFromUtf8("корпус") / pathFromUtf8(package) / pathFromUtf8("вход.спл");
        std::string refused;
        for (const tp::Violation& limit : tp::unsupported(typed(context.root(), file)))
        {
            refused += limit.function + ": " + limit.message + "\n";
        }
        context.expectEqual(refused, std::string(), std::string(package) + ": без отказов");
    }
}
