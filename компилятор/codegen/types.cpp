#include "codegen/emission.hpp"

#include <algorithm>
#include <charconv>

namespace splav::codegen
{

namespace
{

namespace llvmir = mlir::LLVM;

unsigned integerWidth(std::string_view name)
{
    const std::optional<Layout> shape = builtinLayout(name);
    return shape && shape->size <= 8 ? static_cast<unsigned>(shape->size * 8) : 0;
}

bool fatReference(const TypePtr& inner)
{
    return inner && (inner->kind == TypeKind::Function || (inner->kind == TypeKind::Named && inner->builtin == "дин"));
}

}

bool Emitter::isVoid(const TypePtr& type)
{
    return !type || type->kind == TypeKind::Void || type->kind == TypeKind::Never;
}

bool Emitter::niche(const TypePtr& type)
{
    return type && type->kind == TypeKind::Optional && type->inner
        && ((type->inner->kind == TypeKind::Reference && !fatReference(type->inner->inner))
            || type->inner->kind == TypeKind::Function);
}

bool Emitter::fatNiche(const TypePtr& type)
{
    return type && type->kind == TypeKind::Optional && type->inner && type->inner->kind == TypeKind::Reference
        && fatReference(type->inner->inner);
}

bool Emitter::isClosureReference(const TypePtr& type)
{
    return type && type->kind == TypeKind::Reference && type->inner && type->inner->kind == TypeKind::Function;
}

bool Emitter::isAggregate(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Named:
    case TypeKind::Tuple:
    case TypeKind::Array:
    case TypeKind::Str:
    case TypeKind::Slice:
    case TypeKind::Vector:
        return true;
    case TypeKind::Optional:
        return !niche(type);
    case TypeKind::Reference:
    case TypeKind::Pointer:
        return fatReference(type->inner);
    default:
        return false;
    }
}

uint64_t Emitter::itemCount(const TypePtr& type)
{
    uint64_t count = 0;
    std::from_chars(type->builtin.data(), type->builtin.data() + type->builtin.size(), count);
    return count;
}

bool Emitter::isSequence(const TypePtr& type)
{
    return type && (type->kind == TypeKind::Array || type->kind == TypeKind::Slice);
}

bool Emitter::isInteger(const TypePtr& type)
{
    return type && (type->kind == TypeKind::Integer || type->kind == TypeKind::LiteralInteger);
}

bool Emitter::isFloat(const TypePtr& type)
{
    return type && (type->kind == TypeKind::Float || type->kind == TypeKind::LiteralFloat);
}

bool Emitter::isSigned(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    return type->kind == TypeKind::LiteralInteger
        || (type->kind == TypeKind::Integer && (type->builtin.starts_with("ц") || type->builtin == "смещ"));
}

mlir::Type Emitter::scalarType(const TypePtr& type)
{
    if (!type)
    {
        return {};
    }
    switch (type->kind)
    {
    case TypeKind::Integer:
    {
        const unsigned width = integerWidth(type->builtin);
        return width != 0 ? builder.getIntegerType(width) : mlir::Type();
    }
    case TypeKind::LiteralInteger:
        return builder.getI64Type();
    case TypeKind::Char:
        return builder.getI32Type();
    case TypeKind::Bool:
        return builder.getI1Type();
    case TypeKind::Float:
        if (type->builtin == "в32")
        {
            return builder.getF32Type();
        }
        return type->builtin == "в64" ? mlir::Type(builder.getF64Type()) : mlir::Type();
    case TypeKind::LiteralFloat:
        return builder.getF64Type();
    case TypeKind::Reference:
    case TypeKind::Pointer:
        return fatReference(type->inner) ? mlir::Type() : pointerType();
    case TypeKind::Function:
        return pointerType();
    case TypeKind::Optional:
        return niche(type) ? scalarType(type->inner) : mlir::Type();
    default:
        return {};
    }
}

mlir::Type Emitter::requiredType(const TypePtr& type, uint32_t offset)
{
    if (mlir::Type result = scalarType(type))
    {
        return result;
    }
    report(offset, "тип `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
    return builder.getI32Type();
}

bool Emitter::supported(const TypePtr& type)
{
    if (isVoid(type))
    {
        return true;
    }
    if (!isAggregate(type))
    {
        return static_cast<bool>(scalarType(type));
    }
    switch (type->kind)
    {
    case TypeKind::Named:
        return type->builtin != "дин" && entry(type) != nullptr && !entry(type)->columns;
    case TypeKind::Tuple:
        return std::all_of(
            type->arguments.begin(), type->arguments.end(), [this](const TypePtr& item) { return supported(item); });
    case TypeKind::Array:
    case TypeKind::Slice:
    case TypeKind::Vector:
    case TypeKind::Optional:
        return supported(type->inner);
    default:
        return true;
    }
}

Layout Emitter::layout(const TypePtr& type) const
{
    return tp::layoutOf(program, type);
}

uint64_t Emitter::stride(const TypePtr& type) const
{
    return layout(type).size;
}

const tp::TypeEntry* Emitter::entry(const TypePtr& type) const
{
    if (!type || type->kind != TypeKind::Named)
    {
        return nullptr;
    }
    const std::string name = tp::typeName(type);
    const auto found = std::lower_bound(program.types.begin(), program.types.end(), name,
        [](const tp::TypeEntry& item, const std::string& wanted) { return item.name < wanted; });
    return found != program.types.end() && found->name == name ? &*found : nullptr;
}

std::optional<Variants> Emitter::variants(const TypePtr& type) const
{
    if (fatNiche(type))
    {
        return Variants{8, {{}, {0}}, {{}, {type->inner}}, true};
    }
    if (type && type->kind == TypeKind::Optional && !niche(type))
    {
        const Layout payload = layout(type->inner);
        const uint64_t offset = payload.align > 1 ? payload.align : 1;
        return Variants{1, {{}, {offset}}, {{}, {type->inner}}};
    }
    const tp::TypeEntry* found = entry(type);
    if (found == nullptr || !found->enumeration)
    {
        return std::nullopt;
    }
    Variants result;
    result.tagBytes = found->tagBytes;
    for (const tp::Variant& item : found->variants)
    {
        result.offsets.push_back(item.offsets);
        result.payload.push_back(item.payload);
    }
    return result;
}

std::vector<uint64_t> Emitter::tupleOffsets(const TypePtr& type) const
{
    std::vector<Layout> items;
    for (const TypePtr& item : type->arguments)
    {
        items.push_back(layout(item));
    }
    return recordPlacement(RecordShape{}, std::move(items)).offsets;
}

}
