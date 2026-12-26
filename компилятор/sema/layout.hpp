#pragma once

#include "sema/syntax_view.hpp"

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace splav
{

struct Layout
{
    uint64_t size = 0;
    uint64_t align = 1;
};

struct Placement
{
    Layout layout;
    std::vector<uint64_t> offsets;
};

struct EnumPlacement
{
    Layout layout;
    uint64_t tagBytes = 1;
    std::vector<std::vector<uint64_t>> offsets;
};

struct RecordShape
{
    bool packed = false;
    bool dense = false;
    bool columns = false;
    uint64_t minimumAlign = 1;
    std::vector<uint64_t> fieldAlignments;
};

constexpr Layout THIN_POINTER{8, 8};
constexpr Layout FAT_POINTER{16, 8};

RecordShape recordShape(const SyntaxNodeView& declaration);
Placement recordPlacement(const RecordShape& shape, std::vector<Layout> fields);
EnumPlacement enumPlacement(const std::vector<std::vector<Layout>>& payloads);
std::optional<Layout> builtinLayout(std::string_view name);
Layout arrayLayout(Layout element, uint64_t length);
Layout vectorLayout(uint64_t elementBytes, uint64_t length);
Layout optionalLayout(Layout payload, bool niche);

}
