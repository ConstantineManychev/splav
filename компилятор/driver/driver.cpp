#include "driver/driver.hpp"

#include "codegen/backend.hpp"
#include "format/formatter.hpp"
#include "interp/comptime.hpp"
#include "interp/interpreter.hpp"
#include "lsp/server.hpp"
#include "sema/checker.hpp"
#include "sema/memory/ast.hpp"
#include "sema/memory/check.hpp"
#include "sema/names.hpp"
#include "sema/program.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"
#include "syntax/parser.hpp"
#include "tp/builder.hpp"
#include "tp/dump.hpp"
#include "tp/limits.hpp"
#include "tp/validator.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>

namespace splav
{

namespace
{

using Arguments = std::span<const std::string>;

struct Command
{
    std::string_view name;
    std::string_view latinName;
    std::string_view summary;
    int (*run)(Arguments);
};

struct Options
{
    Language language = Language::Russian;
    std::optional<ParseMode> mode;
    std::vector<std::string> paths;
    std::optional<std::string> library;
    std::optional<std::string> output;
    codegen::Artifact artifact = codegen::Artifact::Executable;
    unsigned optimization = 2;
    bool check = false;
    bool lowered = false;
    bool typed = false;
    bool valid = true;
};

constexpr std::string_view STANDARD_INPUT = "-";
constexpr uint16_t UNUSED_BINDING = 202;
constexpr std::string_view MANIFEST_NAME = "пакет.спл";

Options parseOptions(Arguments arguments)
{
    constexpr std::string_view MODE = "--режим=";
    constexpr std::string_view LANGUAGE = "--язык=";
    constexpr std::string_view LIBRARY = "--библиотека=";
    constexpr std::string_view BUDGET = "--бюджет-компил=";
    constexpr std::string_view OUTPUT = "--выход=";
    constexpr std::string_view OPTIMIZATION = "--оптимизация=";
    constexpr std::string_view ARTIFACT = "--выдать=";
    Options options;
    for (const std::string& argument : arguments)
    {
        const std::string_view view = argument;
        if (view.starts_with(MODE))
        {
            const std::string_view value = view.substr(MODE.size());
            if (value == "модуль")
            {
                options.mode = ParseMode::Module;
            }
            else if (value == "фрагмент")
            {
                options.mode = ParseMode::Fragment;
            }
            else if (value == "манифест")
            {
                options.mode = ParseMode::Manifest;
            }
            else
            {
                options.valid = false;
            }
        }
        else if (view == "--тп")
        {
            options.typed = true;
        }
        else if (view == "--аст")
        {
            options.lowered = true;
        }
        else if (view.starts_with(LANGUAGE))
        {
            const std::string_view value = view.substr(LANGUAGE.size());
            if (value == "en")
            {
                options.language = Language::English;
            }
            else if (value != "ru")
            {
                options.valid = false;
            }
        }
        else if (view.starts_with(LIBRARY))
        {
            options.library = std::string(view.substr(LIBRARY.size()));
        }
        else if (view.starts_with(OUTPUT))
        {
            options.output = std::string(view.substr(OUTPUT.size()));
        }
        else if (view.starts_with(OPTIMIZATION))
        {
            const std::string_view value = view.substr(OPTIMIZATION.size());
            if (value == "0")
            {
                options.optimization = 0;
            }
            else if (value != "2")
            {
                options.valid = false;
            }
        }
        else if (view.starts_with(ARTIFACT))
        {
            const std::string_view value = view.substr(ARTIFACT.size());
            if (value == "объект")
            {
                options.artifact = codegen::Artifact::Object;
            }
            else if (value == "llvm")
            {
                options.artifact = codegen::Artifact::LlvmIr;
            }
            else if (value == "mlir")
            {
                options.artifact = codegen::Artifact::Mlir;
            }
            else if (value != "программа")
            {
                options.valid = false;
            }
        }
        else if (view.starts_with(BUDGET))
        {
            const std::string_view value = view.substr(BUDGET.size());
            uint64_t budget = 0;
            const auto [end, failure] = std::from_chars(value.data(), value.data() + value.size(), budget);
            if (failure != std::errc() || end != value.data() + value.size() || budget == 0)
            {
                writeStandardError("сплав: `--бюджет-компил` ждёт целое число шагов больше нуля, получено «"
                    + std::string(value) + "»\n");
                options.valid = false;
            }
            else
            {
                setComptimeStepBudget(budget);
            }
        }
        else if (view == "--проверить" || view == "--check")
        {
            options.check = true;
        }
        else if (view.starts_with("--"))
        {
            options.valid = false;
        }
        else
        {
            options.paths.push_back(argument);
        }
    }
    return options;
}

std::optional<std::string> readSource(const std::string& path)
{
    if (path == STANDARD_INPUT)
    {
        return readStandardInput();
    }
    return readFile(pathFromUtf8(path));
}

ParseMode modeFor(const Options& options, const std::string& path)
{
    if (options.mode)
    {
        return *options.mode;
    }
    const bool manifest = path != STANDARD_INPUT && utf8FromPath(pathFromUtf8(path).filename()) == MANIFEST_NAME;
    return manifest ? ParseMode::Manifest : ParseMode::Module;
}

std::optional<std::filesystem::path> libraryFor(const Options& options, const std::filesystem::path& file)
{
    std::optional<std::filesystem::path> library = options.library
        ? std::optional(pathFromUtf8(*options.library))
        : findLibraryRoot(std::filesystem::absolute(file).parent_path());
    if (!library)
    {
        library = findLibraryRoot(std::filesystem::current_path());
    }
    return library;
}

bool libraryFound(const Options& options, const std::filesystem::path& file)
{
    if (libraryFor(options, file))
    {
        return true;
    }
    writeStandardError("сплав: для «" + utf8FromPath(file)
        + "» не найдена библиотека ядра: укажите `--библиотека=путь` или запустите из каталога с `библиотека/`\n");
    return false;
}

Program programFor(const Options& options, const std::filesystem::path& file)
{
    return Program(findPackageRoot(file), libraryFor(options, file));
}

std::optional<std::filesystem::path> snapshotsFor(const Options& options, const std::filesystem::path& file)
{
    const std::optional<std::filesystem::path> library = libraryFor(options, file);
    if (!library)
    {
        return std::nullopt;
    }
    const std::filesystem::path snapshots =
        std::filesystem::absolute(*library).parent_path() / pathFromUtf8("модель") / pathFromUtf8("заголовки");
    if (!std::filesystem::is_directory(snapshots))
    {
        return std::nullopt;
    }
    return snapshots;
}

bool blocksLaterStages(const std::vector<Report>& reports)
{
    return std::any_of(
        reports.begin(), reports.end(), [](const Report& report) { return report.code != UNUSED_BINDING; });
}

enum class MemoryCheck
{
    Skipped,
    Performed,
};

std::vector<Report> checkedReports(Program& program, Module& module, Language language, MemoryCheck memory,
    const std::optional<std::filesystem::path>& snapshots = std::nullopt)
{
    std::vector<Report> reports = resolveNames(program, module, language, makeComptimeEvaluator);
    if (blocksLaterStages(reports) || !program.brokenDependencies(module).empty())
    {
        return reports;
    }
    std::vector<Report> later = checkTypes(program, module, language, makeComptimeEvaluator);
    if (later.empty() && memory == MemoryCheck::Performed)
    {
        later = memory::checkMemory(program, module, snapshots, language, makeComptimeEvaluator);
    }
    reports.insert(reports.end(), later.begin(), later.end());
    std::stable_sort(reports.begin(), reports.end(),
        [](const Report& left, const Report& right) { return left.offset < right.offset; });
    return reports;
}

bool reportBrokenDependencies(const Program& program, const Module& entry, Language language)
{
    const std::vector<const Module*> broken = program.brokenDependencies(entry);
    for (const Module* module : broken)
    {
        for (const Diagnostic& diagnostic : module->syntax)
        {
            writeStandardError(
                utf8FromPath(module->path) + ":" + renderDiagnostic(diagnostic, module->source, language) + "\n");
        }
    }
    return !broken.empty();
}

bool reportNames(const Options& options, const std::string& path)
{
    const std::filesystem::path file = pathFromUtf8(path);
    Program program = programFor(options, file);
    Module* module = program.loadEntry(file);
    if (module == nullptr)
    {
        return true;
    }
    std::vector<Report> reports =
        checkedReports(program, *module, options.language, MemoryCheck::Performed, snapshotsFor(options, file));
    if (reportBrokenDependencies(program, *module, options.language))
    {
        return false;
    }
    for (const Report& report : reports)
    {
        writeStandardError(path + ":" + renderReport(report, module->source, options.language) + "\n");
    }
    return reports.empty();
}

std::string canonicallySpelled(const Options& options, const std::string& path, const std::string& source)
{
    const std::filesystem::path file = pathFromUtf8(path);
    Program program = programFor(options, file);
    Module* module = program.loadEntry(file);
    if (module == nullptr || module->source != source)
    {
        return source;
    }
    std::string result = source;
    const std::vector<Respelling> respellings = canonicalSpellings(program, *module);
    for (auto respelling = respellings.rbegin(); respelling != respellings.rend(); ++respelling)
    {
        result.replace(respelling->offset, respelling->length, respelling->text);
    }
    return result;
}

bool reportDiagnostics(const Parse& parsed, std::string_view source, const std::string& path, Language language)
{
    for (const Diagnostic& diagnostic : parsed.diagnostics)
    {
        writeStandardError(path + ":" + renderDiagnostic(diagnostic, source, language) + "\n");
    }
    return parsed.diagnostics.empty();
}

int printVersion(Arguments)
{
    writeStandardOutput("сплав " SPLAV_VERSION "\n");
    return 0;
}

int printTyped(const Options& options, const std::string& path);

int printTree(Arguments arguments)
{
    const Options options = parseOptions(arguments);
    if (!options.valid || options.paths.size() != 1)
    {
        writeStandardError("использование: сплав дерево [--режим=модуль|фрагмент|манифест] [--аст] [--язык=ru|en] "
                           "<файл или ->\n              сплав дерево --тп [--библиотека=путь] <файл или пакет>\n");
        return 2;
    }
    const std::string& path = options.paths.front();
    if (options.typed)
    {
        return printTyped(options, path);
    }
    const std::optional<std::string> source = readSource(path);
    if (!source)
    {
        writeStandardError("сплав: не читается файл «" + path + "»\n");
        return 2;
    }
    const Parse parsed = parse(*source, modeFor(options, path));
    if (options.lowered)
    {
        if (!parsed.diagnostics.empty())
        {
            return reportDiagnostics(parsed, *source, path, options.language) ? 0 : 1;
        }
        writeStandardOutput(memory::dumpTree(memory::Tree(*source, *parsed.root)));
        return 0;
    }
    writeStandardOutput(dumpTree(*parsed.root));
    return reportDiagnostics(parsed, *source, path, options.language) ? 0 : 1;
}

int checkFiles(Arguments arguments)
{
    const Options options = parseOptions(arguments);
    if (!options.valid || options.paths.empty())
    {
        writeStandardError("использование: сплав проверить [--режим=модуль|фрагмент|манифест] [--язык=ru|en] "
                           "[--библиотека=путь] [--бюджет-компил=N] <файлы…>\n");
        return 2;
    }
    bool clean = true;
    for (const std::string& path : options.paths)
    {
        const std::optional<std::string> source = readSource(path);
        if (!source)
        {
            writeStandardError("сплав: не читается файл «" + path + "»\n");
            return 2;
        }
        const ParseMode mode = modeFor(options, path);
        if (mode == ParseMode::Module && path != STANDARD_INPUT && !libraryFound(options, pathFromUtf8(path)))
        {
            return 2;
        }
        const Parse parsed = parse(*source, mode);
        const bool syntaxClean = reportDiagnostics(parsed, *source, path, options.language);
        const bool namesClean =
            !syntaxClean || mode != ParseMode::Module || path == STANDARD_INPUT || reportNames(options, path);
        clean = syntaxClean && namesClean && clean;
    }
    return clean ? 0 : 1;
}

int formatFiles(Arguments arguments)
{
    const Options options = parseOptions(arguments);
    if (!options.valid || options.paths.empty())
    {
        writeStandardError(
            "использование: сплав формат [--проверить] [--режим=модуль|фрагмент|манифест] <файлы или ->\n");
        return 2;
    }
    bool clean = true;
    for (const std::string& path : options.paths)
    {
        const std::optional<std::string> source = readSource(path);
        if (!source)
        {
            writeStandardError("сплав: не читается файл «" + path + "»\n");
            return 2;
        }
        const ParseMode mode = modeFor(options, path);
        const std::string respelled =
            mode == ParseMode::Module && path != STANDARD_INPUT ? canonicallySpelled(options, path, *source) : *source;
        const Parse parsed = parse(respelled, mode);
        if (!reportDiagnostics(parsed, respelled, path, options.language))
        {
            clean = false;
            continue;
        }
        const std::string formatted = format(*parsed.root);
        if (options.check)
        {
            if (formatted != *source)
            {
                writeStandardError(path + ": формат отличается от канонического\n");
                clean = false;
            }
        }
        else if (path == STANDARD_INPUT)
        {
            writeStandardOutput(formatted);
        }
        else if (formatted != *source && !writeFile(pathFromUtf8(path), formatted))
        {
            writeStandardError("сплав: не записывается файл «" + path + "»\n");
            return 2;
        }
    }
    return clean ? 0 : 1;
}

void writeOutput(bool error, std::string_view text)
{
    if (error)
    {
        writeStandardError(text);
    }
    else
    {
        writeStandardOutput(text);
    }
}

bool readyToRun(Program& program, const Options& options, Module& module, const std::string& path)
{
    bool clean = true;
    for (const std::unique_ptr<Module>& loaded : program.modules())
    {
        for (const Diagnostic& diagnostic : loaded->syntax)
        {
            writeStandardError(utf8FromPath(loaded->path) + ":"
                + renderDiagnostic(diagnostic, loaded->source, options.language) + "\n");
            clean = false;
        }
    }
    if (!clean)
    {
        return false;
    }
    const std::vector<Report> reports = checkedReports(program, module, options.language, MemoryCheck::Skipped);
    if (reportBrokenDependencies(program, module, options.language))
    {
        return false;
    }
    for (const Report& report : reports)
    {
        writeStandardError(path + ":" + renderReport(report, module.source, options.language) + "\n");
    }
    return reports.empty();
}

std::filesystem::path entryFile(const std::string& path);

std::string positionText(std::string_view source, uint32_t offset)
{
    size_t line = 1;
    size_t column = 1;
    for (size_t index = 0; index < offset && index < source.size(); ++index)
    {
        if (source[index] == '\n')
        {
            ++line;
            column = 1;
        }
        else
        {
            column += (static_cast<unsigned char>(source[index]) & 0xC0) != 0x80 ? 1 : 0;
        }
    }
    return std::to_string(line) + ":" + std::to_string(column);
}

int printTyped(const Options& options, const std::string& path)
{
    const std::filesystem::path file = entryFile(path);
    if (!libraryFound(options, file))
    {
        return 2;
    }
    const auto program = std::make_shared<Program>(findPackageRoot(file), libraryFor(options, file));
    Module* module = program->loadEntry(file);
    if (module == nullptr)
    {
        writeStandardError("сплав: не читается файл «" + utf8FromPath(file) + "»\n");
        return 2;
    }
    bool clean = true;
    for (const std::unique_ptr<Module>& loaded : program->modules())
    {
        for (const Diagnostic& diagnostic : loaded->syntax)
        {
            writeStandardError(utf8FromPath(loaded->path) + ":"
                + renderDiagnostic(diagnostic, loaded->source, options.language) + "\n");
            clean = false;
        }
    }
    if (!clean)
    {
        return 1;
    }
    const std::vector<Report> reports =
        checkedReports(*program, *module, options.language, MemoryCheck::Performed, snapshotsFor(options, file));
    if (reportBrokenDependencies(*program, *module, options.language))
    {
        return 1;
    }
    for (const Report& report : reports)
    {
        writeStandardError(utf8FromPath(file) + ":" + renderReport(report, module->source, options.language) + "\n");
        clean = false;
    }
    const tp::Program typed = tp::build(program, *module, makeComptimeEvaluator);
    writeStandardOutput(tp::dump(typed));
    for (const tp::Violation& violation : tp::validate(typed))
    {
        const Module* source = program->find(violation.module);
        writeStandardError(violation.module + ":"
            + (source != nullptr ? positionText(source->source, violation.offset) : std::to_string(violation.offset))
            + " ТП `" + violation.function + "`: " + violation.message + "\n");
        clean = false;
    }
    return clean ? 0 : 1;
}

std::filesystem::path entryFile(const std::string& path)
{
    const std::filesystem::path target = pathFromUtf8(path);
    std::error_code error;
    if (std::filesystem::is_directory(target, error))
    {
        return target / pathFromUtf8("вход.спл");
    }
    return target;
}

int runFile(Arguments arguments)
{
    size_t split = 0;
    while (split < arguments.size() && std::string_view(arguments[split]).starts_with("--"))
    {
        ++split;
    }
    const Options options = parseOptions(arguments.subspan(0, split));
    if (!options.valid || split >= arguments.size())
    {
        writeStandardError("использование: сплав запустить [--библиотека=путь] [--язык=ru|en] [--бюджет-компил=N] "
                           "<файл или каталог пакета> [аргументы программы…]\n");
        return 2;
    }
    const std::string& path = arguments[split];
    const std::filesystem::path file = entryFile(path);
    if (!libraryFound(options, file))
    {
        return 2;
    }
    Program program = programFor(options, file);
    Module* module = program.loadEntry(file);
    if (module == nullptr)
    {
        writeStandardError("сплав: не читается файл «" + utf8FromPath(file) + "»\n");
        return 2;
    }
    if (!readyToRun(program, options, *module, utf8FromPath(file)))
    {
        return 1;
    }
    RunOptions run;
    run.arguments.push_back(path);
    for (size_t index = split + 1; index < arguments.size(); ++index)
    {
        run.arguments.push_back(arguments[index]);
    }
    run.write = writeOutput;
    return runProgram(program, *module, run);
}

std::filesystem::path defaultOutput(const Options& options, const std::string& path)
{
    std::filesystem::path target = pathFromUtf8(path);
    if (!target.has_filename())
    {
        target = target.parent_path();
    }
    std::filesystem::path output = std::filesystem::absolute(target).lexically_normal().stem();
    switch (options.artifact)
    {
    case codegen::Artifact::Executable:
#ifdef _WIN32
        output += u8".exe";
#endif
        break;
    case codegen::Artifact::Object:
        output += u8".o";
        break;
    case codegen::Artifact::LlvmIr:
        output += u8".ll";
        break;
    case codegen::Artifact::Mlir:
        output += u8".mlir";
        break;
    }
    return output;
}

int buildProgram(Arguments arguments)
{
    const Options options = parseOptions(arguments);
    if (!options.valid || options.paths.size() != 1)
    {
        writeStandardError("использование: сплав собрать [--библиотека=путь] [--язык=ru|en] [--выход=путь] "
                           "[--оптимизация=0|2] [--выдать=программа|объект|llvm|mlir] <файл или каталог пакета>\n");
        return 2;
    }
    const std::string& path = options.paths.front();
    const std::filesystem::path file = entryFile(path);
    if (!libraryFound(options, file))
    {
        return 2;
    }
    const auto program = std::make_shared<Program>(findPackageRoot(file), libraryFor(options, file));
    Module* module = program->loadEntry(file);
    if (module == nullptr)
    {
        writeStandardError("сплав: не читается файл «" + utf8FromPath(file) + "»\n");
        return 2;
    }
    if (!readyToRun(*program, options, *module, utf8FromPath(file)))
    {
        return 1;
    }
    const std::vector<Report> memory =
        checkedReports(*program, *module, options.language, MemoryCheck::Performed, snapshotsFor(options, file));
    for (const Report& report : memory)
    {
        writeStandardError(utf8FromPath(file) + ":" + renderReport(report, module->source, options.language) + "\n");
    }
    if (!memory.empty())
    {
        return 1;
    }
    const tp::Program typed = tp::build(program, *module, makeComptimeEvaluator);
    const auto positionIn = [&](const std::string& name, uint32_t offset)
    {
        const Module* source = program->find(name);
        return source == nullptr ? name
                                 : utf8FromPath(source->path.filename()) + ":" + positionText(source->source, offset);
    };
    bool clean = true;
    for (const tp::Violation& violation : tp::validate(typed))
    {
        writeStandardError("сплав: внутренняя ошибка ТП: " + positionIn(violation.module, violation.offset) + " `"
            + violation.function + "`: " + violation.message + "\n");
        clean = false;
    }
    if (!clean)
    {
        return 1;
    }
    const auto unsupportedAt = [&](const std::string& name, uint32_t offset, const std::string& message)
    {
        const Module* source = program->find(name);
        const Report report{702, offset, 0, message, {}};
        writeStandardError(source == nullptr
                ? name + ": " + message + "\n"
                : utf8FromPath(source->path) + ":" + renderReport(report, source->source, options.language) + "\n");
        clean = false;
    };
    std::vector<tp::Violation> refused = tp::unsupported(typed);
    std::sort(refused.begin(), refused.end(), [](const tp::Violation& left, const tp::Violation& right)
    { return std::tie(left.module, left.offset) < std::tie(right.module, right.offset); });
    for (const tp::Violation& violation : refused)
    {
        unsupportedAt(violation.module, violation.offset, violation.message);
    }
    if (!clean)
    {
        return 1;
    }
    codegen::Options build;
    build.artifact = options.artifact;
    build.optimization = options.optimization;
    build.output = options.output ? pathFromUtf8(*options.output) : defaultOutput(options, path);
    codegen::Result result = codegen::build(typed, module->name, positionIn, build);
    std::sort(result.unsupported.begin(), result.unsupported.end(),
        [](const codegen::Failure& left, const codegen::Failure& right)
    { return std::tie(left.module, left.offset) < std::tie(right.module, right.offset); });
    for (const codegen::Failure& failure : result.unsupported)
    {
        unsupportedAt(failure.module, failure.offset, failure.message);
    }
    if (!result.error.empty())
    {
        writeStandardError("сплав: " + result.error + "\n");
        clean = false;
    }
    return clean ? 0 : 1;
}

std::vector<std::filesystem::path> testFiles(const std::string& path)
{
    const std::filesystem::path target = pathFromUtf8(path);
    std::error_code error;
    if (!std::filesystem::is_directory(target, error))
    {
        return {target};
    }
    std::vector<std::filesystem::path> files;
    for (const auto& item : std::filesystem::recursive_directory_iterator(target, error))
    {
        const std::string name = utf8FromPath(item.path().filename());
        if (item.is_regular_file() && name.ends_with(".спл") && name != MANIFEST_NAME)
        {
            files.push_back(item.path());
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

int testFilesCommand(Arguments arguments)
{
    const Options options = parseOptions(arguments);
    if (!options.valid || options.paths.empty())
    {
        writeStandardError(
            "использование: сплав тест [--библиотека=путь] [--язык=ru|en] [--бюджет-компил=N] <файлы или каталоги…>\n");
        return 2;
    }
    size_t total = 0;
    size_t passed = 0;
    bool clean = true;
    for (const std::string& path : options.paths)
    {
        for (const std::filesystem::path& file : testFiles(path))
        {
            if (!libraryFound(options, file))
            {
                return 2;
            }
            Program program = programFor(options, file);
            Module* module = program.loadEntry(file);
            if (module == nullptr)
            {
                writeStandardError("сплав: не читается файл «" + utf8FromPath(file) + "»\n");
                return 2;
            }
            if (!readyToRun(program, options, *module, utf8FromPath(file)))
            {
                clean = false;
                continue;
            }
            RunOptions run;
            run.arguments.push_back(utf8FromPath(file));
            run.write = writeOutput;
            const std::vector<TestOutcome> outcomes = runTests(program, *module, run);
            if (outcomes.empty())
            {
                continue;
            }
            std::string report = utf8FromPath(file) + "\n";
            for (const TestOutcome& outcome : outcomes)
            {
                const std::string_view mark = outcome.passed ? "  ✓ " : outcome.skipped ? "  – " : "  ✗ ";
                report += std::string(mark) + outcome.name
                    + (outcome.passed         ? std::string()
                            : outcome.skipped ? ": пропущено, " + outcome.message
                                              : ": " + outcome.message)
                    + "\n";
                passed += outcome.passed || outcome.skipped ? 1 : 0;
            }
            total += outcomes.size();
            writeStandardOutput(report);
        }
    }
    writeStandardOutput("итого: " + std::to_string(passed) + " из " + std::to_string(total) + "\n");
    return clean && passed == total ? 0 : 1;
}

std::optional<size_t> contentLength()
{
    constexpr std::string_view LENGTH = "Content-Length:";
    std::optional<size_t> length;
    for (;;)
    {
        const std::optional<std::string> header = readStandardLine();
        if (!header)
        {
            return std::nullopt;
        }
        if (header->empty() && length)
        {
            return length;
        }
        if (header->starts_with(LENGTH))
        {
            const size_t start = header->find_first_not_of(' ', LENGTH.size());
            size_t value = 0;
            if (start != std::string::npos)
            {
                std::from_chars(header->data() + start, header->data() + header->size(), value);
            }
            length = value;
        }
    }
}

int serveLanguage(Arguments arguments)
{
    const Options options = parseOptions(arguments);
    if (!options.valid || !options.paths.empty())
    {
        writeStandardError("использование: сплав lsp [--библиотека=путь]\n");
        return 2;
    }
    lsp::Server server(options.library ? std::optional(pathFromUtf8(*options.library)) : std::nullopt);
    while (!server.finished())
    {
        const std::optional<size_t> length = contentLength();
        const std::optional<std::string> body = length ? readStandardBytes(*length) : std::nullopt;
        if (!body)
        {
            break;
        }
        const std::optional<lsp::Json> message = lsp::Json::parse(*body);
        if (!message)
        {
            continue;
        }
        for (const lsp::Json& reply : server.handle(*message))
        {
            const std::string text = reply.dump();
            writeStandardOutput("Content-Length: " + std::to_string(text.size()) + "\r\n\r\n" + text);
        }
    }
    return server.exitCode();
}

constexpr std::array COMMANDS = {
    Command{"формат", "fmt", "привести файлы к каноническому виду", formatFiles},
    Command{"проверить", "check", "проверить синтаксис файлов", checkFiles},
    Command{"запустить", "run", "исполнить программу интерпретатором", runFile},
    Command{"собрать", "build", "скомпилировать программу в исполняемый файл", buildProgram},
    Command{"тест", "test", "исполнить функции `[Тест]` интерпретатором", testFilesCommand},
    Command{"дерево", "tree", "отладочная печать синтаксического дерева", printTree},
    Command{"lsp", "language-server", "языковой сервер для редактора (LSP по stdio)", serveLanguage},
    Command{"версия", "version", "напечатать версию компилятора", printVersion},
};

int printUsage()
{
    std::string text = "использование: сплав <команда> [аргументы]\n\nкоманды:\n";
    for (const Command& command : COMMANDS)
    {
        text += "  ";
        text += command.name;
        text += " (";
        text += command.latinName;
        text += ") — ";
        text += command.summary;
        text += "\n";
    }
    writeStandardError(text);
    return 2;
}

}

int runDriver(const std::vector<std::string>& arguments)
{
    if (arguments.size() < 2)
    {
        return printUsage();
    }
    const std::string_view requested = arguments[1];
    for (const Command& command : COMMANDS)
    {
        if (requested == command.name || requested == command.latinName)
        {
            return command.run(Arguments(arguments).subspan(2));
        }
    }
    writeStandardError("сплав: неизвестная команда «" + arguments[1] + "»\n");
    return printUsage();
}

}
