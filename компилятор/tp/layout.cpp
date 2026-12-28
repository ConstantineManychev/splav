#include "tp/layout.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <functional>
#include <map>
#include <string>

namespace splav::tp
{

namespace
{

constexpr std::string_view DYN_MARK = "дин";

using NamedLayout = std::function<Layout(const TypePtr&)>;

uint64_t lengthOf(const TypePtr& type)
{
    uint64_t length = 0;
    std::from_chars(type->builtin.data(), type->builtin.data() + type->builtin.size(), length);
    return length;
}

Layout measure(const TypePtr& type, const NamedLayout& named)
{
    if (!type)
    {
        return {};
    }
    switch (type->kind)
    {
    case TypeKind::Bool:
        return builtinLayout("бул").value_or(Layout{});
    case TypeKind::Char:
        return builtinLayout("сим").value_or(Layout{});
    case TypeKind::Str:
    case TypeKind::Slice:
    case TypeKind::Meta:
        return FAT_POINTER;
    case TypeKind::Integer:
    case TypeKind::Float:
        return builtinLayout(type->builtin).value_or(Layout{});
    case TypeKind::Reference:
        return type->inner && (type->inner->kind == TypeKind::Function || isDyn(type->inner)) ? FAT_POINTER
                                                                                              : THIN_POINTER;
    case TypeKind::Pointer:
        return isDyn(type->inner) ? FAT_POINTER : THIN_POINTER;
    case TypeKind::Function:
        return THIN_POINTER;
    case TypeKind::Array:
        return arrayLayout(measure(type->inner, named), lengthOf(type));
    case TypeKind::Vector:
        return vectorLayout(measure(type->inner, named).size, lengthOf(type));
    case TypeKind::Tuple:
    {
        std::vector<Layout> elements;
        for (const TypePtr& element : type->arguments)
        {
            elements.push_back(measure(element, named));
        }
        return recordPlacement(RecordShape{}, std::move(elements)).layout;
    }
    case TypeKind::Optional:
    {
        const bool niche =
            type->inner && (type->inner->kind == TypeKind::Reference || type->inner->kind == TypeKind::Function);
        return optionalLayout(measure(type->inner, named), niche);
    }
    case TypeKind::Named:
        return named(type);
    default:
        return {};
    }
}

class Placer
{
public:
    Placer(std::vector<TypeEntry>& table, const std::vector<RecordShape>& recordShapes)
        : types(table), shapes(recordShapes), placed(table.size(), false)
    {
        for (size_t index = 0; index < types.size(); ++index)
        {
            positions.emplace(types[index].name, index);
        }
    }

    void place(size_t index)
    {
        if (placed[index])
        {
            return;
        }
        placed[index] = true;
        TypeEntry& entry = types[index];
        const NamedLayout named = [this](const TypePtr& type) { return namedLayout(type); };
        if (entry.enumeration)
        {
            std::vector<std::vector<Layout>> payloads;
            for (const Variant& variant : entry.variants)
            {
                std::vector<Layout> fields;
                for (const TypePtr& payload : variant.payload)
                {
                    fields.push_back(measure(payload, named));
                }
                payloads.push_back(std::move(fields));
            }
            const EnumPlacement placement = enumPlacement(payloads);
            entry.layout = placement.layout;
            entry.tagBytes = placement.tagBytes;
            for (size_t variant = 0; variant < entry.variants.size(); ++variant)
            {
                entry.variants[variant].offsets = placement.offsets[variant];
            }
            return;
        }
        std::vector<Layout> fields;
        for (const Field& field : entry.fields)
        {
            fields.push_back(measure(field.type, named));
        }
        const Placement placement = recordPlacement(shapes[index], std::move(fields));
        entry.layout = placement.layout;
        for (size_t field = 0; field < entry.fields.size(); ++field)
        {
            entry.fields[field].offset = placement.offsets[field];
        }
    }

private:
    Layout namedLayout(const TypePtr& type)
    {
        const auto found = positions.find(typeName(type));
        if (found == positions.end())
        {
            return {};
        }
        place(found->second);
        return types[found->second].layout;
    }

    std::vector<TypeEntry>& types;
    const std::vector<RecordShape>& shapes;
    std::vector<bool> placed;
    std::map<std::string, size_t> positions;
};

}

bool isDyn(const TypePtr& type)
{
    return type && type->kind == TypeKind::Named && type->builtin == DYN_MARK;
}

void placeTypes(std::vector<TypeEntry>& types, const std::vector<RecordShape>& shapes)
{
    Placer placer(types, shapes);
    for (size_t index = 0; index < types.size(); ++index)
    {
        placer.place(index);
    }
}

Layout layoutOf(const Program& program, const TypePtr& type)
{
    return measure(type, [&program](const TypePtr& named) -> Layout
    {
        const std::string name = typeName(named);
        const auto found = std::lower_bound(program.types.begin(), program.types.end(), name,
            [](const TypeEntry& entry, const std::string& wanted) { return entry.name < wanted; });
        return found != program.types.end() && found->name == name ? found->layout : Layout{};
    });
}

}
