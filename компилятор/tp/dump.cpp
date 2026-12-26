#include "tp/dump.hpp"

#include "sema/declarations.hpp"
#include "sema/program.hpp"

#include <string_view>

namespace splav::tp
{

namespace
{

std::string listOf(const std::vector<TypePtr>& types)
{
    std::string result;
    for (const TypePtr& type : types)
    {
        result += (result.empty() ? "" : ", ") + typeName(type);
    }
    return result;
}

void dumpNode(const Node& node, size_t depth, std::string& into)
{
    into += std::string(depth * 2, ' ') + opName(node.op);
    if (!node.text.empty())
    {
        into += " " + node.text;
    }
    if (node.index != NO_LOCAL)
    {
        const bool local = node.op == Op::Local || node.op == Op::Let || node.op == Op::PatternBind;
        into += (local ? " %" : " #") + std::to_string(node.index);
    }
    if (node.type && node.type->kind != TypeKind::Void)
    {
        into += " : " + typeName(node.type);
    }
    if (!node.cleanup.empty())
    {
        into += " очистка";
        for (const uint32_t id : node.cleanup)
        {
            into += " " + std::to_string(id);
        }
    }
    into += "\n";
    for (const Node& child : node.children)
    {
        dumpNode(child, depth + 1, into);
    }
}

void dumpLocals(const std::vector<Local>& locals, size_t depth, std::string& into)
{
    for (size_t index = 0; index < locals.size(); ++index)
    {
        const Local& local = locals[index];
        into += std::string(depth * 2, ' ') + "%" + std::to_string(index) + " " + local.name + ": "
            + typeName(local.type) + (local.mutableBinding ? " изм" : "") + "\n";
    }
}

void dumpFunction(const Function& function, std::string& into)
{
    std::string parameters;
    for (const uint32_t id : function.parameters)
    {
        parameters += (parameters.empty() ? "" : ", ") + std::string("%") + std::to_string(id);
    }
    into += "функция " + function.name + "(" + parameters + ") -> " + typeName(function.result)
        + (function.regionParameter ? " требует регион" : "") + (function.external ? " внешняя" : "")
        + (function.test ? " тест" : "") + "\n";
    dumpLocals(function.locals, 1, into);
    for (size_t index = 0; index < function.cleanups.size(); ++index)
    {
        const Cleanup& cleanup = function.cleanups[index];
        into += "  очистка " + std::to_string(index)
            + (cleanup.kind == CleanupKind::Deferred ? " отложенное" : " конец региона") + "\n";
        if (cleanup.kind == CleanupKind::Deferred)
        {
            dumpNode(cleanup.body, 2, into);
        }
    }
    if (!function.external)
    {
        dumpNode(function.body, 1, into);
    }
}

}

std::string typeName(const TypePtr& type)
{
    if (!type)
    {
        return "?";
    }
    switch (type->kind)
    {
    case TypeKind::Unknown:
        return "?";
    case TypeKind::Never:
        return "никогда";
    case TypeKind::Void:
        return "пусто";
    case TypeKind::LiteralInteger:
        return "компил_цел";
    case TypeKind::LiteralFloat:
        return "компил_вещ";
    case TypeKind::Meta:
        return "тип";
    case TypeKind::Bool:
    case TypeKind::Char:
    case TypeKind::Str:
    case TypeKind::Integer:
    case TypeKind::Float:
        return type->builtin;
    case TypeKind::Parameter:
        return type->builtin + "?";
    case TypeKind::Reference:
        return std::string(type->mutableAccess ? "&изм " : "&") + typeName(type->inner);
    case TypeKind::Optional:
        return "?" + typeName(type->inner);
    case TypeKind::Slice:
        return std::string(type->builtin == SENTINEL ? "[:0]" : "[]") + (type->mutableAccess ? "изм " : "")
            + typeName(type->inner);
    case TypeKind::Array:
        return "[" + (type->builtin.empty() ? std::string("_") : type->builtin) + "]" + typeName(type->inner);
    case TypeKind::Pointer:
        return std::string(type->builtin == SENTINEL ? "[*:0]" : "*") + typeName(type->inner);
    case TypeKind::Tuple:
        return "(" + listOf(type->arguments) + ")";
    case TypeKind::Vector:
        return "Вектор(" + typeName(type->inner) + ", " + type->builtin + ")";
    case TypeKind::Function:
        return "функ(" + listOf(type->arguments) + (type->variadic ? ", ..." : "") + ") -> " + typeName(type->inner);
    case TypeKind::Named:
    {
        std::string name = type->decl->module->name + "." + type->decl->display;
        if (!type->arguments.empty())
        {
            name += "(" + listOf(type->arguments) + ")";
        }
        return type->builtin.empty() ? name : type->builtin + " " + name;
    }
    }
    return "?";
}

std::string opName(Op op)
{
    static constexpr std::string_view NAMES[] = {"ошибка", "блок", "пусть", "присвоить", "присвоить-с", "разобрать",
        "выполнить", "отбросить", "возврат", "прервать", "продолжить", "если", "пока", "по-диапазону", "по-элементам",
        "по-итератору", "регион", "через", "опасно", "область", "отложить", "запуск", "литерал", "локальное", "конст",
        "функция", "вариант", "структура", "массив", "вектор", "кортеж", "диапазон", "поле", "элемент", "срез", "длина",
        "вызов", "вызов-значения", "вызов-дин", "вызов-выводимый", "встроенное", "операция", "минус", "бит_не", "не",
        "и", "или", "сравнить", "в", "это", "как", "привести", "ссылка", "разыменовать", "попытка", "компил",
        "замыкание", "выбор", "ветвь", "вместе", "первый", "образец-любой", "образец-имя", "образец-значение",
        "образец-конст", "образец-вариант", "образец-структура", "образец-кортеж", "образец-или"};
    static_assert(std::size(NAMES) == static_cast<size_t>(Op::PatternOr) + 1);
    return std::string(NAMES[static_cast<size_t>(op)]);
}

std::string dump(const Program& program)
{
    std::string result;
    for (const TypeEntry& type : program.types)
    {
        result += "тип " + type.name + (type.enumeration ? " переч" : " структ") + "\n";
        for (const Field& field : type.fields)
        {
            result += "  " + field.name + ": " + typeName(field.type) + "\n";
        }
        for (const Variant& variant : type.variants)
        {
            result += "  " + variant.name + "(" + listOf(variant.payload) + ")\n";
        }
    }
    for (const Constant& constant : program.constants)
    {
        result += "конст " + constant.name + ": " + typeName(constant.type) + "\n";
        dumpLocals(constant.locals, 1, result);
        dumpNode(constant.value, 1, result);
    }
    for (const Function& function : program.functions)
    {
        dumpFunction(function, result);
    }
    return result;
}

}
