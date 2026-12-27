#include "codegen/linker.hpp"

#include "support/process.hpp"
#include "support/utf8_path.hpp"

#include <system_error>
#include <vector>

namespace splav::codegen
{

namespace
{

std::filesystem::path runtimeLibrary()
{
    if (const std::optional<std::string> chosen = environmentVariable("SPLAV_RUNTIME"))
    {
        return pathFromUtf8(*chosen);
    }
    const std::filesystem::path libraries = executablePath().parent_path().parent_path() / u8"lib";
#ifdef _WIN32
    return libraries / u8"splav_rt.lib";
#else
    return libraries / u8"libsplav_rt.a";
#endif
}

}

std::string link(const std::filesystem::path& object, const std::filesystem::path& output)
{
    const std::filesystem::path runtime = runtimeLibrary();
    std::error_code error;
    if (!std::filesystem::is_regular_file(runtime, error))
    {
        return "не найдена библиотека рантайма «" + utf8FromPath(runtime) + "»";
    }
    const std::string linker = environmentVariable("SPLAV_LINKER").value_or(SPLAV_DEFAULT_LINKER);
    std::vector<std::string> arguments{linker};
#ifdef SPLAV_LINKER_IS_MSVC
    arguments.insert(arguments.end(),
        {"/nologo", utf8FromPath(object), utf8FromPath(runtime), "shell32.lib", "/Fe:" + utf8FromPath(output)});
#else
    arguments.insert(arguments.end(), {utf8FromPath(object), utf8FromPath(runtime), "-o", utf8FromPath(output)});
#ifdef _WIN32
    arguments.push_back("-lshell32");
#else
    arguments.push_back("-pthread");
#endif
#endif
    const std::optional<int> status = runProcess(arguments);
    if (!status)
    {
        return "не запускается компоновщик «" + linker + "»";
    }
    if (*status != 0)
    {
        return "компоновщик «" + linker + "» завершился с кодом " + std::to_string(*status);
    }
    return {};
}

}
