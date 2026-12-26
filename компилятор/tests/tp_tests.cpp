#include "interp/comptime.hpp"
#include "sema/checker.hpp"
#include "sema/memory/check.hpp"
#include "sema/names.hpp"
#include "sema/program.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"
#include "tests/test.hpp"
#include "tp/builder.hpp"
#include "tp/dump.hpp"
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
