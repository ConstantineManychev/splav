#include "sema/layout.hpp"

#include "sema/naming.hpp"
#include "syntax/literals.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <numeric>
#include <utility>

namespace splav
{

namespace
{

using enum SyntaxKind;

constexpr uint64_t SMALL_TAG_LIMIT = 256;
constexpr uint64_t MEDIUM_TAG_LIMIT = 65536;

constexpr std::array SCALARS = std::to_array<std::pair<std::string_view, Layout>>({
    {"бул", {1, 1}},
    {"ц8", {1, 1}},
    {"н8", {1, 1}},
    {"ц16", {2, 2}},
    {"н16", {2, 2}},
    {"в16", {2, 2}},
    {"ц32", {4, 4}},
    {"н32", {4, 4}},
    {"в32", {4, 4}},
    {"сим", {4, 4}},
    {"ц64", {8, 8}},
    {"н64", {8, 8}},
    {"в64", {8, 8}},
    {"разм", {8, 8}},
    {"ц128", {16, 16}},
    {"н128", {16, 16}},
    {"стр", FAT_POINTER},
    {"тип", FAT_POINTER},
});

uint64_t roundUp(uint64_t value, uint64_t alignment)
{
    return alignment <= 1 ? value : (value + alignment - 1) / alignment * alignment;
}

std::optional<uint64_t> attributeNumber(const SyntaxNodeView& node, std::string_view name)
{
    for (const SyntaxNodeView& attribute : node.nodes())
    {
        const std::optional<SyntaxToken> identifier = attribute.token(Identifier);
        if (attribute.kind() != Attribute || !identifier || nameKey(identifier->text) != nameKey(name))
        {
            continue;
        }
        for (const SyntaxToken& token : attribute.tokens())
        {
            if (token.kind == Integer)
            {
                return decodeInteger(token.text).value_or(0);
            }
        }
        for (const SyntaxNodeView& argument : attribute.nodes())
        {
            if (const std::optional<SyntaxToken> first = argument.firstToken(); first && first->kind == Integer)
            {
                return decodeInteger(first->text).value_or(0);
            }
        }
        return 0;
    }
    return std::nullopt;
}

Placement placeFields(const std::vector<Layout>& fields, uint64_t start, bool dense, uint64_t minimumAlign)
{
    std::vector<size_t> order(fields.size());
    std::iota(order.begin(), order.end(), size_t{0});
    if (dense)
    {
        std::stable_sort(order.begin(), order.end(),
            [&](size_t left, size_t right) { return fields[left].align > fields[right].align; });
    }
    Placement placed{{start, std::max<uint64_t>(1, minimumAlign)}, std::vector<uint64_t>(fields.size(), 0)};
    for (const size_t index : order)
    {
        placed.layout.size = roundUp(placed.layout.size, fields[index].align);
        placed.offsets[index] = placed.layout.size;
        placed.layout.size += fields[index].size;
        placed.layout.align = std::max(placed.layout.align, fields[index].align);
    }
    return placed;
}

}

RecordShape recordShape(const SyntaxNodeView& declaration)
{
    RecordShape shape;
    shape.packed = attributeNumber(declaration, "Упакованный").has_value();
    shape.dense = attributeNumber(declaration, "Плотный").has_value();
    shape.columns = declaration.hasToken(KwSet);
    shape.minimumAlign = attributeNumber(declaration, "Выравнивание").value_or(1);
    if (const SyntaxNodeView list = declaration.node(FieldList))
    {
        for (const SyntaxNodeView& field : list.nodes())
        {
            if (field.kind() == Field && field.token(Identifier))
            {
                shape.fieldAlignments.push_back(attributeNumber(field, "Выравнивание").value_or(1));
            }
        }
    }
    return shape;
}

Placement recordPlacement(const RecordShape& shape, std::vector<Layout> fields)
{
    for (size_t index = 0; index < fields.size(); ++index)
    {
        if (index < shape.fieldAlignments.size())
        {
            fields[index].align = std::max(fields[index].align, shape.fieldAlignments[index]);
        }
        if (shape.packed)
        {
            fields[index].align = 1;
        }
    }
    if (shape.columns)
    {
        Placement columns{{0, 1}, std::vector<uint64_t>(fields.size(), 0)};
        for (const Layout& field : fields)
        {
            columns.layout.size += field.size;
            columns.layout.align = std::max(columns.layout.align, field.align);
        }
        return columns;
    }
    Placement placed = placeFields(fields, 0, shape.dense, shape.minimumAlign);
    placed.layout.size = roundUp(placed.layout.size, placed.layout.align);
    return placed;
}

EnumPlacement enumPlacement(const std::vector<std::vector<Layout>>& payloads)
{
    EnumPlacement result;
    result.tagBytes = payloads.size() <= SMALL_TAG_LIMIT ? 1 : payloads.size() <= MEDIUM_TAG_LIMIT ? 2 : 4;
    uint64_t payloadAlign = 1;
    for (const std::vector<Layout>& fields : payloads)
    {
        for (const Layout& field : fields)
        {
            payloadAlign = std::max(payloadAlign, field.align);
        }
    }
    const uint64_t payloadOffset = roundUp(result.tagBytes, payloadAlign);
    uint64_t end = result.tagBytes;
    for (const std::vector<Layout>& fields : payloads)
    {
        Placement placed = placeFields(fields, payloadOffset, false, 1);
        end = std::max(end, placed.layout.size);
        result.offsets.push_back(std::move(placed.offsets));
    }
    result.layout.align = std::max(result.tagBytes, payloadAlign);
    result.layout.size = roundUp(end, result.layout.align);
    return result;
}

std::optional<Layout> builtinLayout(std::string_view name)
{
    for (const auto& [candidate, layout] : SCALARS)
    {
        if (candidate == name)
        {
            return layout;
        }
    }
    return std::nullopt;
}

Layout arrayLayout(Layout element, uint64_t length)
{
    return Layout{element.size * length, element.align};
}

Layout vectorLayout(uint64_t elementBytes, uint64_t length)
{
    uint64_t bytes = 1;
    while (bytes < elementBytes * length)
    {
        bytes *= 2;
    }
    return Layout{bytes, bytes};
}

Layout optionalLayout(Layout payload, bool niche)
{
    if (niche)
    {
        return payload;
    }
    const uint64_t offset = roundUp(1, payload.align);
    const uint64_t align = std::max<uint64_t>(1, payload.align);
    return Layout{roundUp(offset + payload.size, align), align};
}

}
