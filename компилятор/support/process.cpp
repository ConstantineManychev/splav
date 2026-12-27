#include "support/process.hpp"

#include "support/utf8_path.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <spawn.h>
#include <sys/wait.h>

#include <cerrno>
#include <cstdlib>

extern char** environ;
#endif

namespace splav
{

#ifdef _WIN32

namespace
{

std::wstring wideFromUtf8(std::string_view text)
{
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

std::wstring quotedArgument(const std::wstring& argument)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (const wchar_t symbol : argument)
    {
        if (symbol == L'\\')
        {
            ++slashes;
            continue;
        }
        result.append(symbol == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        result.push_back(symbol);
        slashes = 0;
    }
    result.append(slashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

}

std::filesystem::path executablePath()
{
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length < buffer.size())
        {
            buffer.resize(length);
            return std::filesystem::path(buffer);
        }
        buffer.resize(buffer.size() * 2);
    }
}

std::optional<std::string> environmentVariable(std::string_view name)
{
    const std::wstring key = wideFromUtf8(name);
    const DWORD size = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (size == 0)
    {
        return std::nullopt;
    }
    std::wstring value(size, L'\0');
    value.resize(GetEnvironmentVariableW(key.c_str(), value.data(), size));
    return utf8FromPath(std::filesystem::path(value));
}

std::optional<int> runProcess(const std::vector<std::string>& arguments)
{
    std::wstring line;
    for (const std::string& argument : arguments)
    {
        line += line.empty() ? L"" : L" ";
        line += quotedArgument(wideFromUtf8(argument));
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
    {
        return std::nullopt;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}

#else

std::filesystem::path executablePath()
{
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) != 0)
    {
        return {};
    }
    std::error_code error;
    return std::filesystem::canonical(pathFromUtf8(buffer.c_str()), error);
#else
    std::error_code error;
    return std::filesystem::read_symlink(u8"/proc/self/exe", error);
#endif
}

std::optional<std::string> environmentVariable(std::string_view name)
{
    const char* value = std::getenv(std::string(name).c_str());
    return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
}

std::optional<int> runProcess(const std::vector<std::string>& arguments)
{
    std::vector<std::string> storage = arguments;
    std::vector<char*> pointers;
    for (std::string& argument : storage)
    {
        pointers.push_back(argument.data());
    }
    pointers.push_back(nullptr);
    pid_t child = 0;
    if (storage.empty() || posix_spawnp(&child, pointers.front(), nullptr, nullptr, pointers.data(), environ) != 0)
    {
        return std::nullopt;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            return std::nullopt;
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

#endif

}
