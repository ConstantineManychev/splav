#include "support/file_io.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>

namespace splav
{

std::optional<std::string> readFile(const std::filesystem::path& path)
{
    std::error_code error;
    if (std::filesystem::is_directory(path, error))
    {
        return std::nullopt;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
    {
        return std::nullopt;
    }
    std::string contents((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (stream.bad())
    {
        return std::nullopt;
    }
    return contents;
}

bool writeFile(const std::filesystem::path& path, std::string_view contents)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
    {
        return false;
    }
    stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    stream.flush();
    return stream.good();
}

std::string readStandardInput()
{
    std::string contents;
    char chunk[65536];
    for (;;)
    {
        const size_t count = std::fread(chunk, 1, sizeof(chunk), stdin);
        contents.append(chunk, count);
        if (count < sizeof(chunk))
        {
            return contents;
        }
    }
}

std::optional<std::string> readStandardLine()
{
    std::string line;
    for (;;)
    {
        const int symbol = std::fgetc(stdin);
        if (symbol == EOF)
        {
            return line.empty() ? std::nullopt : std::optional<std::string>(line);
        }
        if (symbol == '\n')
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            return line;
        }
        line.push_back(static_cast<char>(symbol));
    }
}

std::optional<std::string> readStandardBytes(size_t count)
{
    std::string contents(count, '\0');
    size_t filled = 0;
    while (filled < count)
    {
        const size_t read = std::fread(contents.data() + filled, 1, count - filled, stdin);
        if (read == 0)
        {
            return std::nullopt;
        }
        filled += read;
    }
    return contents;
}

void writeStandardOutput(std::string_view text)
{
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
}

void writeStandardError(std::string_view text)
{
    std::fwrite(text.data(), 1, text.size(), stderr);
}

}
