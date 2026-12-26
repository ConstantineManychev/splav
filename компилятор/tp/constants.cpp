#include "tp/constants.hpp"

#include "sema/declarations.hpp"
#include "sema/naming.hpp"
#include "unicode/unicode.hpp"

#include <array>
#include <charconv>
#include <cstddef>

namespace splav::tp
{

namespace
{

constexpr std::string_view GROWABLE_ARRAY = "Массив";

Node node(Op op, TypePtr type, uint32_t offset, std::string text = {})
{
    Node built;
    built.op = op;
    built.type = std::move(type);
    built.offset = offset;
    built.text = std::move(text);
    return built;
}

Node broken(uint32_t offset)
{
    return node(Op::Error, unknownType(), offset, "значение времени сборки не переносится в исполняемый код");
}

std::string spelledQuoted(std::string_view text, char quote)
{
    std::string result(1, quote);
    for (const char symbol : text)
    {
        switch (symbol)
        {
        case '\n':
            result += "\\n";
            break;
        case '\t':
            result += "\\t";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\0':
            result += "\\0";
            break;
        default:
            if (symbol == quote || symbol == '\\')
            {
                result += '\\';
            }
            result += symbol;
        }
    }
    return result + quote;
}

std::string spelledFloat(double value)
{
    std::array<char, 64> buffer{};
    const std::to_chars_result written = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    return std::string(buffer.data(), written.ptr);
}

Node literal(const ConstantValue& value, const TypePtr& type, uint32_t offset)
{
    Node built = node(Op::Literal, type, offset);
    switch (value.kind)
    {
    case ConstantValue::Kind::Bool:
        built.text = value.magnitude != 0 ? "да" : "нет";
        built.literal = Scalar{value.magnitude != 0};
        return built;
    case ConstantValue::Kind::Integer:
        built.text = (value.negative ? "-" : "") + std::to_string(value.magnitude);
        built.literal = Scalar{value.magnitude, value.negative};
        return built;
    case ConstantValue::Kind::Float:
        built.text = spelledFloat(value.real);
        built.literal = Scalar{value.real};
        return built;
    case ConstantValue::Kind::Char:
    {
        std::string character;
        unicode::appendUtf8(character, static_cast<char32_t>(value.magnitude));
        built.text = spelledQuoted(character, '\'');
        built.literal = Scalar{value.magnitude};
        return built;
    }
    default:
        built.text = value.kind == ConstantValue::Kind::Type ? value.text : spelledQuoted(value.text, '"');
        built.literal = Scalar{value.text};
        return built;
    }
}

Node sequence(
    Op op, const ConstantValue& value, const TypePtr& type, const TypePtr& element, uint32_t offset, Typer& typer)
{
    Node built = node(op, type, offset);
    for (const ConstantValue& item : value.items)
    {
        built.children.push_back(materialize(item, element, offset, typer));
    }
    return built;
}

Node record(const ConstantValue& value, const TypePtr& type, uint32_t offset, Typer& typer)
{
    if (type->kind == TypeKind::Tuple && type->arguments.size() == value.items.size())
    {
        Node built = node(Op::Tuple, type, offset);
        for (size_t index = 0; index < value.items.size(); ++index)
        {
            built.children.push_back(materialize(value.items[index], type->arguments[index], offset, typer));
        }
        return built;
    }
    if (type->kind != TypeKind::Named || type->decl->kind != DeclKind::Struct)
    {
        return broken(offset);
    }
    const std::vector<TypePtr> fields = typer.fields(type);
    if (fields.size() != value.items.size() || fields.size() > type->decl->fields.size())
    {
        return broken(offset);
    }
    Node built = node(Op::Struct, type, offset);
    for (size_t index = 0; index < fields.size(); ++index)
    {
        Node field = node(Op::Field, fields[index], offset, type->decl->fields[index].display);
        field.index = static_cast<uint32_t>(index);
        field.children.push_back(materialize(value.items[index], fields[index], offset, typer));
        built.children.push_back(std::move(field));
    }
    return built;
}

Node variant(const ConstantValue& value, const TypePtr& type, uint32_t offset, Typer& typer)
{
    std::vector<TypePtr> payload;
    std::string name;
    if (type->kind == TypeKind::Optional)
    {
        name = value.variant == 1 ? "Есть" : "Ничего";
        if (value.variant == 1)
        {
            payload.push_back(type->inner);
        }
    }
    else if (type->kind == TypeKind::Named && type->decl->kind == DeclKind::Enum
        && value.variant < type->decl->variants.size())
    {
        name = type->decl->variants[value.variant].display;
        const std::vector<std::vector<TypePtr>> variants = typer.variants(type);
        if (value.variant < variants.size())
        {
            payload = variants[value.variant];
        }
    }
    else
    {
        return broken(offset);
    }
    if (payload.size() != value.items.size())
    {
        return broken(offset);
    }
    Node built = node(Op::Variant, type, offset, name);
    built.index = value.variant;
    for (size_t index = 0; index < payload.size(); ++index)
    {
        built.children.push_back(materialize(value.items[index], payload[index], offset, typer));
    }
    return built;
}

}

bool isGrowableArray(const TypePtr& type)
{
    return type && type->kind == TypeKind::Named && type->decl->key == nameKey(GROWABLE_ARRAY)
        && type->arguments.size() == 1;
}

Node materialize(const ConstantValue& value, const TypePtr& type, uint32_t offset, Typer& typer)
{
    if (!type || type->kind == TypeKind::Unknown)
    {
        return broken(offset);
    }
    if (type->kind == TypeKind::Reference)
    {
        Node built = node(Op::Borrow, type, offset);
        built.children.push_back(materialize(value, type->inner, offset, typer));
        return built;
    }
    switch (value.kind)
    {
    case ConstantValue::Kind::Unit:
        return node(Op::Block, type, offset);
    case ConstantValue::Kind::Record:
        return record(value, type, offset, typer);
    case ConstantValue::Kind::Variant:
        return variant(value, type, offset, typer);
    case ConstantValue::Kind::Sequence:
        if (type->kind == TypeKind::Array)
        {
            return sequence(Op::Array, value, type, type->inner, offset, typer);
        }
        if (type->kind == TypeKind::Vector)
        {
            return sequence(Op::Vector, value, type, type->inner, offset, typer);
        }
        if (type->kind == TypeKind::Slice)
        {
            return sequence(Op::Static, value, type, type->inner, offset, typer);
        }
        return isGrowableArray(type) ? sequence(Op::Static, value, type, type->arguments.front(), offset, typer)
                                     : broken(offset);
    default:
        return literal(value, type, offset);
    }
}

}
