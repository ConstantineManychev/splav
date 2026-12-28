#include "interp/comptime.hpp"
#include "interp/interpreter.hpp"
#include "sema/checker.hpp"
#include "sema/memory/check.hpp"
#include "sema/names.hpp"
#include "sema/program.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"
#include "tests/corpus.hpp"
#include "tests/test.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace splav;

constexpr std::string_view NAME_EXAMPLES = "корпус/злые-имена";
constexpr std::string_view TYPE_EXAMPLES = "корпус/злые-типы";
constexpr std::string_view PACKAGE_EXAMPLES = "корпус/злые-пакеты/";
constexpr std::string_view MEMORY_EXAMPLES = "корпус/злые";
constexpr std::string_view C_HEADER_IMAGES = "модель/заголовки";
constexpr std::string_view FIXED_TWIN_SUFFIX = ".верно.спл";
constexpr std::string_view DIAGNOSTICS_EXTENSION = ".диаг";
constexpr size_t EXPECTED_NAME_EXAMPLES = 12;
constexpr size_t EXPECTED_TYPE_EXAMPLES = 59;
constexpr size_t EXPECTED_MEMORY_EXAMPLES = 68;
constexpr uint16_t UNUSED_BINDING = 202;
constexpr std::string_view CORPUS_PACKAGES[] = {"json", "эхо", "частицы", "ecs", "сжать"};

std::string reportedFor(Program& program, Module* module, const std::filesystem::path& root, bool withMemory)
{
    if (module == nullptr)
    {
        return "не читается";
    }
    std::vector<Report> reports = resolveNames(program, *module, Language::Russian, makeComptimeEvaluator);
    const bool blocking =
        std::any_of(reports.begin(), reports.end(), [](const Report& report) { return report.code != UNUSED_BINDING; });
    if (!blocking)
    {
        std::vector<Report> later = checkTypes(program, *module, Language::Russian, makeComptimeEvaluator);
        if (later.empty() && withMemory)
        {
            later = memory::checkMemory(
                program, *module, root / pathFromUtf8(C_HEADER_IMAGES), Language::Russian, makeComptimeEvaluator);
        }
        reports.insert(reports.end(), later.begin(), later.end());
        std::stable_sort(reports.begin(), reports.end(),
            [](const Report& left, const Report& right) { return left.offset < right.offset; });
    }
    std::string text;
    for (const Report& report : reports)
    {
        text += (text.empty() ? "" : "\n") + renderReport(report, module->source, Language::Russian);
    }
    return text;
}

std::string resolved(const std::filesystem::path& root, const std::filesystem::path& file, bool withMemory = true)
{
    Program program(findPackageRoot(file), root / pathFromUtf8("библиотека"));
    return reportedFor(program, program.loadEntry(file), root, withMemory);
}

std::string trimmed(std::string text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    {
        text.pop_back();
    }
    return text;
}

size_t compareExamples(test::Context& context, std::string_view directoryName)
{
    const std::filesystem::path directory = context.root() / pathFromUtf8(directoryName);
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
    {
        if (utf8FromPath(entry.path().extension()) == ".спл")
        {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    size_t examples = 0;
    for (const std::filesystem::path& file : files)
    {
        const std::string name = utf8FromPath(file.filename());
        const std::string actual = resolved(context.root(), file);
        if (name.ends_with(FIXED_TWIN_SUFFIX))
        {
            context.expectEqual(actual, std::string(), name + ": двойник без ошибок");
            continue;
        }
        ++examples;
        std::filesystem::path diagnostics = file;
        diagnostics.replace_extension(pathFromUtf8(DIAGNOSTICS_EXTENSION));
        const std::optional<std::string> expected = readFile(diagnostics);
        context.expect(expected.has_value(), name + ": есть файл .диаг");
        context.expectEqual(actual, trimmed(expected.value_or("")), name);
    }
    return examples;
}

}

SPLAV_TEST(resolvesNameExamples, "имена: злые примеры С02xx дают ровно свой .диаг, двойники чисты")
{
    context.expectEqual(compareExamples(context, NAME_EXAMPLES), EXPECTED_NAME_EXAMPLES, "число злых примеров имён");
}

SPLAV_TEST(checksTypeExamples, "типы: злые примеры С0301–С0330 и С0601 дают ровно свой .диаг, двойники чисты")
{
    context.expectEqual(compareExamples(context, TYPE_EXAMPLES), EXPECTED_TYPE_EXAMPLES, "число злых примеров типов");
}

SPLAV_TEST(checksCorpus, "имена и типы: корпус, библиотека, злые примеры памяти и сочетания без ошибок")
{
    size_t checked = 0;
    for (const test::CorpusFile& file : test::wellFormedCorpusFiles(context.root()))
    {
        const bool nameExample = (file.name.starts_with(NAME_EXAMPLES) || file.name.starts_with(TYPE_EXAMPLES))
            && !file.name.ends_with(FIXED_TWIN_SUFFIX);
        const bool packageExample = file.name.starts_with(PACKAGE_EXAMPLES)
            && file.name.find(".верно/", PACKAGE_EXAMPLES.size()) == std::string::npos;
        if (file.mode != ParseMode::Module || nameExample || packageExample || file.name.starts_with(C_HEADER_IMAGES))
        {
            continue;
        }
        ++checked;
        const std::string actual = resolved(context.root(), context.root() / pathFromUtf8(file.name), false);
        if (!actual.empty())
        {
            context.fail(file.name + ":\n" + actual);
        }
    }
    context.expect(checked > 600, "проверено больше 600 файлов");
}

SPLAV_TEST(checksMemoryExamples, "память: злые примеры С04xx дают ровно свой .диаг, двойники чисты")
{
    context.expectEqual(
        compareExamples(context, MEMORY_EXAMPLES), EXPECTED_MEMORY_EXAMPLES, "число злых примеров памяти");
}

SPLAV_TEST(reportsMemoryInEnglish, "память: `--язык=en` переводит сообщения и примечания")
{
    const std::filesystem::path file =
        context.root() / pathFromUtf8(MEMORY_EXAMPLES) / pathFromUtf8("09-сокетПослеЗапуска.спл");
    Program program(findPackageRoot(file), context.root() / pathFromUtf8("библиотека"));
    Module* module = program.loadEntry(file);
    const std::vector<Report> reports =
        memory::checkMemory(program, *module, context.root() / pathFromUtf8(C_HEADER_IMAGES), Language::English);
    context.expectEqual(reports.size(), size_t{1}, "одна ошибка");
    if (!reports.empty())
    {
        context.expectEqual(renderReport(reports.front(), module->source, Language::English),
            std::string("18:21 error С0410 «соединение»: value `соединение` has already been moved into a task\n"
                        "  17:30 note «соединение»: moved here: `запуск` moves arguments into the task"),
            "английский вывод");
    }
}

SPLAV_TEST(checksMemoryOfCorpus, "память: модули пяти программ корпуса и библиотеки без ошибок")
{
    size_t checked = 0;
    std::vector<std::filesystem::path> files;
    for (std::string_view package : CORPUS_PACKAGES)
    {
        const std::filesystem::path directory = context.root() / pathFromUtf8("корпус") / pathFromUtf8(package);
        for (const auto& entry : std::filesystem::recursive_directory_iterator(directory))
        {
            files.push_back(entry.path());
        }
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(context.root() / pathFromUtf8("библиотека")))
    {
        files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    for (const std::filesystem::path& file : files)
    {
        const std::string name = utf8FromPath(file.filename());
        if (utf8FromPath(file.extension()) != ".спл" || name == "пакет.спл" || name == "сборка.спл")
        {
            continue;
        }
        ++checked;
        const std::string actual = resolved(context.root(), file);
        if (!actual.empty())
        {
            context.fail(utf8FromPath(file) + ":\n" + actual);
        }
    }
    context.expect(checked >= 25, "проверено не меньше 25 модулей");
}

SPLAV_TEST(respellsYoToDeclaration, "имена: е и ё приводятся к написанию объявления")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = "подключить ядро.ос\n"
                               "\n"
                               "конст ВСЁ: ц32 = 3\n"
                               "\n"
                               "функ ещё(счёт: ц32) -> ц32\n"
                               "{\n"
                               "    возврат счет + ВСЕ\n"
                               "}\n"
                               "\n"
                               "функ вход() -> Итог(пусто, ос.ОшибкаВвода)\n"
                               "{\n"
                               "    изм счетчик: ц32 = 0\n"
                               "    счётчик += еще(1)\n"
                               "    `счетчик` += 1\n"
                               "    возврат Успех()\n"
                               "}\n";
    Module* module = program.loadSource(source, "проба");
    std::string respelled = source;
    const std::vector<Respelling> respellings = canonicalSpellings(program, *module);
    for (auto respelling = respellings.rbegin(); respelling != respellings.rend(); ++respelling)
    {
        respelled.replace(respelling->offset, respelling->length, respelling->text);
    }
    context.expectEqual(respellings.size(), size_t{4}, "число замен");
    context.expect(respelled.find("возврат счёт + ВСЁ") != std::string::npos, "параметр и константа");
    context.expect(respelled.find("    счетчик += ещё(1)") != std::string::npos, "привязка и функция");
    context.expect(respelled.find("`счетчик` += 1") != std::string::npos, "экранированное имя остаётся как написано");
}

SPLAV_TEST(skipsDeadComptimeBranch, "типы: неактивная ветвь `компил если` не проверяется")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(подключить ядро.ос

функ выбрать() -> ц32
{
    компил если 1 > 2
    {
        число: н8 = "не число"
        _ = ос.несуществующая()
        возврат число как ц32
    }
    иначе
    {
        возврат 1
    }
}

функ всегда() -> ц32
{
    компил если 2 > 1
    {
        строка: стр = 5
        _ = строка
    }
    возврат 0
}

функ обобщённая(компил Т: тип, значение: Т) -> ц32
{
    компил если Т == ц32
    {
        возврат значение
    }
    возврат 0
}
)";
    Module* module = program.loadSource(source, "проба");
    std::vector<Report> reports = resolveNames(program, *module, Language::Russian, makeComptimeEvaluator);
    context.expectEqual(reports.size(), size_t{0}, "ошибки имён");
    reports = checkTypes(program, *module, Language::Russian, makeComptimeEvaluator);
    std::string text;
    for (const Report& report : reports)
    {
        text += renderReport(report, module->source, Language::Russian) + "\n";
    }
    context.expectEqual(text, std::string("21:23 ошибка С0303 «5»: ожидался тип `стр`, а получен `компил_цел`\n"),
        "только активная ветвь");
}

SPLAV_TEST(checksMatchCoverage, "типы: полнота `выбор` (С0301) и недостижимые ветви (С0302) как в модели")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(переч Фигура
{
    Круг(радиус: в64)
    Отрезок(ц32, ц32)
    Ничто
}

структ Точка
{
    х: ц32
    у: бул
}

функ пары(п: (бул, бул)) -> ц32
{
    возврат выбор п
    {
        (да, _) => 1
        (_, нет) => 2
    }
}

функ вложенная(о: ?Фигура) -> ц32
{
    возврат выбор о
    {
        Есть(Круг(_)) => 1
        Есть(Ничто) => 2
        Ничего => 3
    }
}

функ поля(т: Точка) -> ц32
{
    возврат выбор т
    {
        Точка { у: да, х: _ } => 1
        Точка { у: нет } => 2
        Точка { х: 3 } => 3
    }
}

функ охрана(ф: Фигура) -> ц32
{
    возврат выбор ф
    {
        Круг(радиус: _) => 1
        Отрезок(первый, _) если первый > 0 => первый
        Ничто => 3
    }
}

функ полная(ф: Фигура, б: бул) -> ц32
{
    возврат выбор (ф, б)
    {
        (Круг(_), _) или (Ничто, _) => 1
        (Отрезок(_, второй), да) => второй
        (Отрезок(первый, _), нет) => первый
    }
}
)";
    Module* module = program.loadSource(source, "проба");
    std::vector<Report> reports = resolveNames(program, *module, Language::Russian, makeComptimeEvaluator);
    context.expectEqual(reports.size(), size_t{0}, "ошибки имён");
    reports = checkTypes(program, *module, Language::Russian, makeComptimeEvaluator);
    std::string text;
    for (const Report& report : reports)
    {
        text += renderReport(report, module->source, Language::Russian) + "\n";
    }
    context.expectEqual(text,
        std::string("16:13 ошибка С0301 «выбор»: `выбор` перебирает не все значения: нет ветви для `(нет, да)`\n"
                    "25:13 ошибка С0301 «выбор»: `выбор` перебирает не все значения: нет ветви для "
                    "`Есть(Отрезок(_, _))`\n"
                    "39:9 ошибка С0302 «Точка { х: 3 }»: ветвь недостижима: все её значения разбирают ветви выше\n"
                    "45:13 ошибка С0301 «выбор»: `выбор` перебирает не все значения: нет ветви для `Отрезок(_, _)`\n"),
        "отчёты о полноте");
}

SPLAV_TEST(skipsDeadComptimeBranchInMemory, "память: неактивная ветвь `компил если` не проверяется")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(функ мёртвая(значения: []ц32) -> &ц32
{
    компил если 1 > 2
    {
        запасное: ц32 = 0
        возврат &запасное
    }
    возврат &значения[0]
}

функ живая(значения: []ц32) -> &ц32
{
    компил если 2 > 1
    {
        запасное: ц32 = 0
        возврат &запасное
    }
    возврат &значения[0]
}
)";
    Module* module = program.loadSource(source, "проба");
    const std::vector<Report> reports = memory::checkMemory(
        program, *module, context.root() / pathFromUtf8(C_HEADER_IMAGES), Language::Russian, makeComptimeEvaluator);
    std::string text;
    for (const Report& report : reports)
    {
        text += renderReport(report, module->source, Language::Russian) + "\n";
    }
    context.expectEqual(text,
        std::string("16:17 ошибка С0405 «&запасное»: ссылка на локальное место `запасное` покидает функцию\n"
                    "  16:9 примечание «возврат»: возвращается здесь\n"),
        "только активная ветвь");
}

SPLAV_TEST(unusedBindingKeepsChecking, "имена: С0202 не останавливает проверку типов и памяти")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(функ типы() -> ц32
{
    лишнее = 1
    возврат "два"
}

функ память(значения: []ц32) -> &ц32
{
    лишнее = значения.длина
    запасное: ц32 = 0
    возврат &запасное
}
)";
    Module* typed = program.loadSource(source.substr(0, source.find("функ память")), "типы");
    context.expectEqual(reportedFor(program, typed, context.root(), true),
        std::string("3:5 ошибка С0202 «лишнее»: привязка `лишнее` не использована\n"
                    "4:13 ошибка С0303 «\"два\"»: ожидался тип `ц32`, а получен `стр`\n"
                    "  1:16 примечание «ц32»: тип результата объявлен здесь"),
        "имена и типы");
    Program memoryProgram(context.root(), context.root() / pathFromUtf8("библиотека"));
    Module* checked = memoryProgram.loadSource(source.substr(source.find("функ память")), "память");
    context.expectEqual(reportedFor(memoryProgram, checked, context.root(), true),
        std::string("3:5 ошибка С0202 «лишнее»: привязка `лишнее` не использована\n"
                    "5:13 ошибка С0405 «&запасное»: ссылка на локальное место `запасное` покидает функцию\n"
                    "  5:5 примечание «возврат»: возвращается здесь"),
        "имена и память");
}

SPLAV_TEST(checksGenericEdges, "типы: ограничения, `дин`, открытый `тип` и литерал в обобщённом вызове")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(подключить ядро.ос

откр типаж Чтение
{
    функ читать(&изм сам, буфер: []изм н8) -> Итог(разм, ос.ОшибкаВвода)
}

функ закрыть(источник: &изм дин Чтение) -> Итог(пусто, ос.ОшибкаВвода)
{
    возврат источник.закрыть()
}

функ размер(компил Т: Сравнение, а: &Т) -> разм
{
    возврат а.размер
}

функ равны(компил Т: Сравнение, а: Т, б: Т) -> бул
{
    возврат а == б
}

функ открытое(компил Т: тип, а: Т, б: Т) -> Т
{
    _ = а.размер
    _ = а.длина()
    если а > б
    {
        возврат а + б
    }
    возврат большее(а, б)
}

функ уточнённое(компил Т: Сравнение, а: Т) -> Т
{
    компил если Т == ц32
    {
        возврат а + 1
    }
    возврат а
}

функ большее(компил Т: Сравнение, а: Т, б: Т) -> Т
{
    если а > б
    {
        возврат а
    }
    возврат б
}

функ вход() -> ц32
{
    х: ц32 = 3
    _ = большее(4, "пять")
    возврат большее(4, х)
}
)";
    Module* module = program.loadSource(source, "проба");
    context.expectEqual(reportedFor(program, module, context.root(), false),
        std::string("10:22 ошибка С0318 «закрыть»: у `дин Чтение` нет метода `закрыть`: его не объявляет типаж "
                    "`Чтение`\n"
                    "15:15 ошибка С0318 «размер»: у `Т` нет поля `размер`: поля параметра типа неизвестны до "
                    "подстановки, доступны только методы ограничения\n"
                    "20:13 ошибка С0318 «а == б»: у `Т` нет оператора `==`: его даёт типаж `Равенство`, а ограничение "
                    "параметра — `Сравнение`\n"
                    "55:17 ошибка С0303 «4»: ожидался тип `стр`, а получен `компил_цел`"),
        "отчёты");
}

SPLAV_TEST(checksMembershipTypes, "типы: стороны `в` одного типа, литерал берёт тип соседа")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(функ вход()
{
    х: ц32 = 5
    а: ц64 = 1
    ряд = [2]ц8{1, 2}
    _ = х в 1..10
    _ = 5 в ряд
    _ = 5 в а..10
    _ = х в а..10
    _ = х в ряд
}
)";
    Module* module = program.loadSource(source, "проба");
    context.expectEqual(reportedFor(program, module, context.root(), false),
        std::string("9:13 ошибка С0304 «а»: `ц32` и `ц64` — разные типы, а неявных преобразований нет: напишите `а как "
                    "ц32`\n"
                    "9:16 ошибка С0304 «10»: `ц32` и `ц64` — разные типы, а неявных преобразований нет: напишите `10 "
                    "как ц32`\n"
                    "10:9 ошибка С0304 «х»: `ц8` и `ц32` — разные типы, а неявных преобразований нет: напишите `х как "
                    "ц8`"),
        "отчёты");
}

SPLAV_TEST(
    checksVectorScalarAndUniqueInference, "типы: скаляр слева от вектора только в умножении, `Уник.новый` выводит `Т`")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(структ Точка
{
    х: ц32
}

функ вход()
{
    а = Вектор(в32, 2){1.0, 2.0}
    _ = 2.0 * а
    _ = а / 2.0
    _ = 2.0 - а
    коробка = Уник.новый(Точка{х: 1})
    отложить коробка.освободить()
    число: Уник(ц64) = Уник.новый(5)
    отложить число.освободить()
    _ = коробка.х + 1
    _ = коробка.у
}
)";
    Module* module = program.loadSource(source, "проба");
    context.expectEqual(reportedFor(program, module, context.root(), false),
        std::string("11:9 ошибка С0303 «2.0»: ожидался тип `Вектор(в32, 2)`, а получен `компил_вещ`\n"
                    "17:17 ошибка С0320 «у»: у типа `Точка` нет поля `у`"),
        "отчёты");
}

SPLAV_TEST(printsFunctionTypesWithoutRecursion, "память: `*` от функции-значения не зацикливает печать типа")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"([Кадровый] структ Список
{
    дела: [4]?&функ() -> ц32
}

функ вход()
{
    изм пустые: [4]?&функ() -> ц32
    дела = Список{дела: пустые}
    цикл дело в дела.дела
    {
        выбор дело
        {
            Есть(ф) => { _ = (*ф)() }
            Ничего => {}
        }
    }
}
)";
    Module* module = program.loadSource(source, "проба");
    context.expectEqual(reportedFor(program, module, context.root(), true), std::string(), "отчёты");
}

SPLAV_TEST(checksCompositeTypes, "типы: составные типы, литералы, нагрузка вариантов и функции-значения")
{
    Program program(context.root(), context.root() / pathFromUtf8("библиотека"));
    const std::string source = R"(подключить ядро.ос

структ Точка
{
    х: ц32
}

структ Отрезок
{
    х: ц32
}

функ взять(т: Точка) -> ц32
{
    возврат т.х
}

функ применить(ф: функ(ц32) -> бул) -> бул
{
    возврат ф(1)
}

функ длина(с: стр) -> бул
{
    возврат с.байты().длина > 0
}

функ итог() -> Итог(ц32, ос.ОшибкаВвода)
{
    возврат Успех("ноль")
}

функ вход() -> ц32
{
    т = Точка{ х: "один" }
    числа = [2]ц32{1, нет}
    е: ?ц32 = Есть("два")
    пары: (ц32, стр) = ("три", 3)
    _ = применить(длина)
    _ = итог()
    _ = числа
    _ = е
    _ = пары
    возврат взять(Отрезок{ х: т.х })
}
)";
    Module* module = program.loadSource(source, "проба");
    context.expectEqual(reportedFor(program, module, context.root(), false),
        std::string("30:19 ошибка С0303 «\"ноль\"»: ожидался тип `ц32`, а получен `стр`\n"
                    "35:19 ошибка С0303 «\"один\"»: ожидался тип `ц32`, а получен `стр`\n"
                    "36:23 ошибка С0303 «нет»: ожидался тип `ц32`, а получен `бул`\n"
                    "37:20 ошибка С0303 «\"два\"»: ожидался тип `ц32`, а получен `стр`\n"
                    "38:24 ошибка С0303 «(\"три\", 3)»: ожидался тип `(ц32, стр)`, а получен `(стр, ц64)`\n"
                    "39:19 ошибка С0303 «длина»: ожидался тип `функ(ц32) -> бул`, а получен `функ(стр) -> бул`\n"
                    "44:19 ошибка С0303 «Отрезок{ х: т.х }»: ожидался тип `Точка`, а получен `Отрезок`"),
        "отчёты");
}

SPLAV_TEST(raisesComptimeBudget, "типы: бюджет `компил` — значение по умолчанию, которое меняет флаг")
{
    const std::filesystem::path twin = context.root() / pathFromUtf8("корпус/злые-типы/37-бюджетКомпил.верно.спл");
    setComptimeStepBudget(50);
    const std::string lowered = resolved(context.root(), twin);
    setComptimeStepBudget(DEFAULT_COMPTIME_STEP_BUDGET);
    const std::string usual = resolved(context.root(), twin);
    context.expectEqual(lowered.rfind("16:15 ошибка С0319", 0) == 0, true, "бюджет 50 шагов исчерпан");
    context.expectEqual(lowered.find("бюджет в 50 шагов") != std::string::npos, true, "сообщение называет бюджет");
    context.expectEqual(usual, std::string(), "бюджет по умолчанию хватает");
}
