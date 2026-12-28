#include "tp/dump.hpp"

#include "sema/declarations.hpp"
#include "sema/program.hpp"

#include <array>
#include <string_view>
#include <utility>

namespace splav::tp
{

namespace
{

constexpr std::array OPERATORS = std::to_array<std::pair<Operator, SyntaxKind>>({
    {Operator::Add, SyntaxKind::Plus},
    {Operator::Subtract, SyntaxKind::Minus},
    {Operator::Multiply, SyntaxKind::Star},
    {Operator::Divide, SyntaxKind::Slash},
    {Operator::Remainder, SyntaxKind::Percent},
    {Operator::WrappingAdd, SyntaxKind::PlusPercent},
    {Operator::WrappingSubtract, SyntaxKind::MinusPercent},
    {Operator::WrappingMultiply, SyntaxKind::StarPercent},
    {Operator::CheckedAdd, SyntaxKind::PlusQuestion},
    {Operator::CheckedSubtract, SyntaxKind::MinusQuestion},
    {Operator::CheckedMultiply, SyntaxKind::StarQuestion},
    {Operator::BitAnd, SyntaxKind::Amp},
    {Operator::BitOr, SyntaxKind::KwBitOr},
    {Operator::BitXor, SyntaxKind::KwBitXor},
    {Operator::ShiftLeft, SyntaxKind::Shl},
    {Operator::ShiftRight, SyntaxKind::Shr},
    {Operator::Equal, SyntaxKind::EqEq},
    {Operator::NotEqual, SyntaxKind::NotEq},
    {Operator::Less, SyntaxKind::Less},
    {Operator::LessEqual, SyntaxKind::LessEq},
    {Operator::Greater, SyntaxKind::Greater},
    {Operator::GreaterEqual, SyntaxKind::GreaterEq},
});

std::string_view conversionName(Conversion conversion)
{
    switch (conversion)
    {
    case Conversion::Never:
        return "никогда";
    case Conversion::Some:
        return "есть";
    case Conversion::ShareReference:
        return "общая";
    case Conversion::ShareSlice:
        return "общий";
    case Conversion::Dynamic:
        return "в-дин";
    case Conversion::Function:
        return "функция";
    case Conversion::Reference:
        return "ссылка";
    case Conversion::DropSentinel:
        return "без-нуля";
    case Conversion::ToPointer:
        return "в-указатель";
    case Conversion::Result:
        return "итог";
    case Conversion::Unique:
        return "уник";
    case Conversion::Pointer:
        return "указатель";
    case Conversion::None:
    case Conversion::Rejected:
        return {};
    }
    return {};
}

std::string details(const Node& node, const std::vector<Local>& locals)
{
    if (node.operation != Operator::None)
    {
        return std::string(operatorSpelling(node.operation));
    }
    if (node.conversion != Conversion::None && node.conversion != Conversion::Rejected)
    {
        return std::string(conversionName(node.conversion));
    }
    if (node.op == Op::Closure)
    {
        std::string list;
        for (const uint32_t id : node.captures)
        {
            list += (list.empty() ? "" : ", ") + locals[id].name + "%" + std::to_string(id);
        }
        return (node.copiesCaptures ? "копия [" : "ссылка [") + list + "]";
    }
    if (node.op == Op::Range || node.op == Op::Slice)
    {
        std::string bounds = node.lowerBound ? "от" : "";
        bounds += node.upperBound ? "до" : "";
        std::string shape = node.inclusive ? "включая" : "";
        shape += !shape.empty() && !bounds.empty() ? " " : "";
        return shape + bounds;
    }
    if (node.incomplete)
    {
        return "неполный";
    }
    if (node.guarded)
    {
        return "если";
    }
    return node.text;
}

std::string listOf(const std::vector<TypePtr>& types)
{
    std::string result;
    for (const TypePtr& type : types)
    {
        result += (result.empty() ? "" : ", ") + typeName(type);
    }
    return result;
}

void dumpNode(const Node& node, const std::vector<Local>& locals, size_t depth, std::string& into)
{
    into += std::string(depth * 2, ' ') + opName(node.op);
    if (const std::string detail = details(node, locals); !detail.empty())
    {
        into += " " + detail;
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
        dumpNode(child, locals, depth + 1, into);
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
        + (function.test ? " тест" : "") + (function.approximate ? " приближённо" : "")
        + (function.noBuiltins ? " без-встроенных" : "") + (function.suspends ? " приостанавливается" : "")
        + (function.foreign.empty() ? std::string() : " внеш \"" + function.foreign + "\"")
        + (function.symbol.empty() ? std::string() : " символ " + function.symbol) + "\n";
    dumpLocals(function.locals, 1, into);
    for (size_t index = 0; index < function.cleanups.size(); ++index)
    {
        const Cleanup& cleanup = function.cleanups[index];
        into += "  очистка " + std::to_string(index)
            + (cleanup.kind == CleanupKind::Deferred ? " отложенное" : " конец региона") + "\n";
        if (cleanup.kind == CleanupKind::Deferred)
        {
            dumpNode(cleanup.body, function.locals, 2, into);
        }
    }
    if (!function.external)
    {
        dumpNode(function.body, function.locals, 1, into);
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
        "функция", "вариант", "структура", "массив", "вектор", "данные", "кортеж", "диапазон", "поле", "поле",
        "элемент", "срез", "длина", "вызов", "вызов-значения", "вызов-дин", "вызов-выводимый", "встроенное", "операция",
        "минус", "бит_не", "не", "и", "или", "сравнить", "в", "это", "как", "привести", "ссылка", "разыменовать",
        "попытка", "компил", "замыкание", "выбор", "ветвь", "вместе", "первый", "образец-любой", "образец-имя",
        "образец-значение", "образец-конст", "образец-вариант", "образец-структура", "образец-кортеж", "образец-или"};
    static_assert(std::size(NAMES) == static_cast<size_t>(Op::PatternOr) + 1);
    return std::string(NAMES[static_cast<size_t>(op)]);
}

Operator operatorOf(SyntaxKind kind)
{
    for (const auto& [operation, token] : OPERATORS)
    {
        if (token == kind)
        {
            return operation;
        }
    }
    return Operator::None;
}

std::string_view operatorSpelling(Operator operation)
{
    for (const auto& [candidate, token] : OPERATORS)
    {
        if (candidate == operation)
        {
            return fixedText(token);
        }
    }
    return {};
}

std::string dump(const Program& program)
{
    std::string result;
    for (const TypeEntry& type : program.types)
    {
        result += "тип " + type.name
            + (type.enumeration    ? " переч"
                    : type.columns ? " набор"
                                   : " структ")
            + " " + std::to_string(type.layout.size) + "/" + std::to_string(type.layout.align) + "\n";
        for (const Field& field : type.fields)
        {
            result += "  " + field.name + ": " + typeName(field.type) + " @" + std::to_string(field.offset) + "\n";
        }
        for (const Variant& variant : type.variants)
        {
            std::string payload;
            for (size_t index = 0; index < variant.payload.size() && index < variant.offsets.size(); ++index)
            {
                payload += (payload.empty() ? "" : ", ") + typeName(variant.payload[index]) + " @"
                    + std::to_string(variant.offsets[index]);
            }
            result += "  " + variant.name + "(" + payload + ")\n";
        }
    }
    for (const ComparisonMethods& methods : program.comparisons)
    {
        result += "сравнение " + methods.type + (methods.equality.empty() ? "" : " равно: " + methods.equality)
            + (methods.ordering.empty() ? "" : " порядок: " + methods.ordering) + "\n";
    }
    for (const MethodTable& table : program.tables)
    {
        result += "таблица " + table.trait + " для " + table.type + ":";
        for (const std::string& method : table.methods)
        {
            result += " " + method;
        }
        result += "\n";
    }
    for (const Constant& constant : program.constants)
    {
        result += "конст " + constant.name + ": " + typeName(constant.type) + "\n";
        dumpLocals(constant.locals, 1, result);
        dumpNode(constant.value, constant.locals, 1, result);
    }
    for (const Function& function : program.functions)
    {
        dumpFunction(function, result);
    }
    return result;
}

}
