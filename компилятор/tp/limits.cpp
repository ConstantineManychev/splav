#include "tp/limits.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <string_view>
#include <utility>

namespace splav::tp
{

namespace
{

constexpr std::array<std::pair<std::string_view, std::string_view>, 3> LATER_MODULES = {{
    {"сеть.", "сеть появится с рантаймом (этап 6)"},
    {"ядро.канал", "каналы появятся с рантаймом (этап 6)"},
    {"ядро.вычислитель", "вычислитель появится на этапе 8"},
}};

constexpr std::array<std::string_view, 2> WIDE_INTEGERS = {"ц128", "н128"};

bool scalarForForeign(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Void:
    case TypeKind::Never:
    case TypeKind::Bool:
    case TypeKind::Char:
    case TypeKind::Integer:
    case TypeKind::Float:
    case TypeKind::Pointer:
    case TypeKind::Function:
        return true;
    case TypeKind::Reference:
        return type->inner && type->inner->kind != TypeKind::Function
            && !(type->inner->kind == TypeKind::Named && !type->inner->builtin.empty());
    case TypeKind::Optional:
        return type->inner && (type->inner->kind == TypeKind::Reference || type->inner->kind == TypeKind::Function)
            && scalarForForeign(type->inner);
    default:
        return false;
    }
}

bool wide(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    if (type->kind == TypeKind::Integer
        && std::find(WIDE_INTEGERS.begin(), WIDE_INTEGERS.end(), type->builtin) != WIDE_INTEGERS.end())
    {
        return true;
    }
    return wide(type->inner) || std::any_of(type->arguments.begin(), type->arguments.end(), wide);
}

bool indirect(Op op)
{
    return op == Op::CallValue || op == Op::CallDynamic;
}

class Survey
{
public:
    explicit Survey(const Program& checked) : program(checked)
    {
        for (const Function& function : program.functions)
        {
            functions[function.name] = &function;
        }
    }

    std::vector<Violation> run()
    {
        markSuspending();
        for (const Function& function : program.functions)
        {
            current = function.name;
            module = function.module;
            if (function.external)
            {
                continue;
            }
            visit(function.body);
            for (const Cleanup& cleanup : function.cleanups)
            {
                visit(cleanup.body);
            }
        }
        for (const Constant& constant : program.constants)
        {
            current = constant.name;
            module = constant.module;
            visit(constant.value);
        }
        return std::move(found);
    }

private:
    bool suspendsIn(const Node& node) const
    {
        if (indirect(node.op))
        {
            return true;
        }
        if ((node.op == Op::Call || node.op == Op::CallDerived || node.op == Op::FunctionRef)
            && suspending.contains(node.text))
        {
            return true;
        }
        return std::any_of(
            node.children.begin(), node.children.end(), [this](const Node& child) { return suspendsIn(child); });
    }

    bool suspendsIn(const Function& function) const
    {
        return function.suspends || suspendsIn(function.body)
            || std::any_of(function.cleanups.begin(), function.cleanups.end(),
                [this](const Cleanup& cleanup) { return suspendsIn(cleanup.body); });
    }

    void markSuspending()
    {
        for (bool changed = true; changed;)
        {
            changed = false;
            for (const Function& function : program.functions)
            {
                if (!suspending.contains(function.name) && suspendsIn(function))
                {
                    suspending.insert(function.name);
                    changed = true;
                }
            }
        }
    }

    void report(uint32_t offset, const std::string& message)
    {
        if (reported.emplace(current, message).second)
        {
            found.push_back(Violation{current, module, offset, message});
        }
    }

    void visit(const Node& node)
    {
        switch (node.op)
        {
        case Op::Spawn:
        case Op::Race:
            report(node.offset, "задачи появятся с рантаймом (этап 6)");
            break;
        case Op::Join:
            if (suspendsIn(node))
            {
                report(node.offset, "`вместе` с точками приостановки появится с рантаймом (этап 6)");
            }
            break;
        case Op::Comptime:
            report(node.offset, "значение `компил` не вычисляется при сборке");
            break;
        case Op::ForEach:
            if (std::any_of(node.children.begin(), node.children.end(),
                    [](const Node& child) { return child.type && child.type->kind == TypeKind::Tuple; }))
            {
                report(node.offset, "цикл по кортежу разных типов пока не поддерживается");
            }
            break;
        case Op::Call:
        case Op::FunctionRef:
            reference(node);
            break;
        default:
            break;
        }
        if (wide(node.type))
        {
            report(node.offset, "`ц128` и `н128` пока не поддерживаются");
        }
        for (const Node& child : node.children)
        {
            visit(child);
        }
    }

    void reference(const Node& node)
    {
        const auto target = functions.find(node.text);
        if (target == functions.end())
        {
            return;
        }
        const Function& callee = *target->second;
        for (const auto& [prefix, reason] : LATER_MODULES)
        {
            if (callee.external && callee.module.starts_with(prefix))
            {
                report(node.offset, std::string(reason));
            }
        }
        if (callee.foreignHeader)
        {
            report(node.offset, "функции из `вставка` появятся на этапе 5");
        }
        if (callee.valueParameters)
        {
            report(node.offset, "`компил`-параметры-значения пока не поддерживаются");
        }
        const bool scalar = scalarForForeign(callee.result)
            && std::all_of(callee.parameters.begin(), callee.parameters.end(),
                [&callee](uint32_t id) { return scalarForForeign(callee.locals[id].type); });
        if (!callee.foreign.empty() && !scalar)
        {
            report(node.offset, "`внеш` со структурой по значению появится на этапе 5");
        }
    }

    const Program& program;
    std::map<std::string, const Function*> functions;
    std::set<std::string> suspending;
    std::set<std::pair<std::string, std::string>> reported;
    std::vector<Violation> found;
    std::string current;
    std::string module;
};

}

std::vector<Violation> unsupported(const Program& program)
{
    return Survey(program).run();
}

}
