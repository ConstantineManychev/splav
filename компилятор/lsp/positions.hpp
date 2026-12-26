#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace splav::lsp
{

struct Position
{
    uint32_t line = 0;
    uint32_t character = 0;
};

class LineIndex
{
public:
    explicit LineIndex(std::string_view source);

    Position position(uint32_t offset) const;
    uint32_t offset(Position position) const;

private:
    std::string text;
    std::vector<uint32_t> starts;
};

std::optional<std::filesystem::path> pathFromUri(std::string_view uri);
std::string uriFromPath(const std::filesystem::path& path);

}
