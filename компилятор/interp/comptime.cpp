#include "interp/comptime.hpp"

#include "interp/interpreter.hpp"
#include "interp/machine.hpp"

#include <charconv>
#include <type_traits>

namespace splav
{

namespace
{

constexpr std::string_view VECTOR_NAME = "Вектор";

Cell typeCell(const TypePtr& type)
{
    if (!isKnown(type))
    {
        return nullptr;
    }
    Value value;
    value.kind = ValueKind::Type;
    switch (type->kind)
    {
    case TypeKind::Named:
        value.decl = type->decl;
        for (const TypePtr& argument : type->arguments)
        {
            Cell converted = typeCell(argument);
            if (!converted)
            {
                return nullptr;
            }
            value.items.push_back(std::move(converted));
        }
        break;
    case TypeKind::Integer:
    case TypeKind::Float:
    case TypeKind::Bool:
    case TypeKind::Char:
    case TypeKind::Str:
    case TypeKind::Void:
        value.name = type->builtin;
        break;
    case TypeKind::Vector:
    {
        const std::optional<Number> element = type->inner ? numberNamed(type->inner->builtin) : std::nullopt;
        size_t length = 0;
        const std::from_chars_result parsed =
            std::from_chars(type->builtin.data(), type->builtin.data() + type->builtin.size(), length);
        if (!element || parsed.ec != std::errc())
        {
            return nullptr;
        }
        value.name = std::string(VECTOR_NAME);
        value.number = *element;
        value.length = length;
        break;
    }
    default:
        return nullptr;
    }
    return makeCell(std::move(value));
}

class InterpreterEvaluator final : public ComptimeEvaluator
{
public:
    InterpreterEvaluator(Program& program, Module& module, Declarations& declarations)
        : machine(program, module, declarations, RunOptions{})
    {
    }

    TypePtr evaluateType(const FunctionInfo& function, const std::vector<TypePtr>& arguments) override
    {
        std::vector<Cell> cells;
        for (const TypePtr& argument : arguments)
        {
            Cell cell = typeCell(argument);
            if (!cell)
            {
                return unknownType();
            }
            cells.push_back(std::move(cell));
        }
        machine.limitSteps(comptimeStepBudget());
        try
        {
            TypePtr type = typeOf(machine.invoke(function, nullptr, std::move(cells)));
            machine.limitSteps(0);
            return type;
        }
        catch (const Exhausted& failure)
        {
            remember(failure);
        }
        catch (const Panic&)
        {
            machine.reset();
        }
        machine.limitSteps(0);
        return unknownType();
    }

    void evaluateValue(const SyntaxNodeView& expression, Module& module) override
    {
        machine.limitSteps(comptimeStepBudget());
        try
        {
            machine.evaluateIn(expression, module);
        }
        catch (const Exhausted& failure)
        {
            remember(failure);
        }
        catch (const Panic&)
        {
            machine.reset();
        }
        catch (const Escape&)
        {
            machine.reset();
        }
        machine.limitSteps(0);
    }

    std::optional<ConstantValue> valueOf(const SyntaxNodeView& expression, Module& module,
        const std::vector<std::pair<std::string, TypePtr>>& bindings) override
    {
        const std::optional<std::vector<Local>> locals = typeBindings(bindings);
        if (!locals)
        {
            return std::nullopt;
        }
        return guarded([&] { return converted(machine.evaluateIn(expression, module, *locals)); });
    }

    std::optional<ConstantValue> constantOf(const std::string& key, Module& owner) override
    {
        return guarded([&]() -> std::optional<ConstantValue>
        {
            const Cell value = machine.constantNamed(key, owner);
            return value ? converted(value) : std::nullopt;
        });
    }

    std::optional<ComptimeExhaustion> takeExhaustion() override
    {
        std::optional<ComptimeExhaustion> taken = std::move(exhaustion);
        exhaustion.reset();
        return taken;
    }

    std::optional<bool> evaluateCondition(const SyntaxNodeView& condition, Module& module,
        const std::vector<std::pair<std::string, TypePtr>>& bindings) override
    {
        const std::optional<std::vector<Local>> locals = typeBindings(bindings);
        if (!locals)
        {
            return std::nullopt;
        }
        return guarded([&]() -> std::optional<bool>
        {
            const Cell value = dereference(machine.evaluateIn(condition, module, *locals));
            return value->kind == ValueKind::Bool ? std::optional<bool>(value->truth) : std::nullopt;
        });
    }

private:
    static std::optional<std::vector<Local>> typeBindings(const std::vector<std::pair<std::string, TypePtr>>& bindings)
    {
        std::vector<Local> locals;
        for (const auto& [key, type] : bindings)
        {
            Cell cell = typeCell(type);
            if (!cell)
            {
                return std::nullopt;
            }
            locals.push_back(Local{key, std::move(cell)});
        }
        return locals;
    }

    template <typename Work>
    std::invoke_result_t<Work> guarded(Work&& work)
    {
        machine.limitSteps(comptimeStepBudget());
        std::invoke_result_t<Work> result;
        try
        {
            result = work();
        }
        catch (const Exhausted& failure)
        {
            remember(failure);
        }
        catch (const Panic&)
        {
            machine.reset();
        }
        catch (const Escape&)
        {
            machine.reset();
        }
        machine.limitSteps(0);
        return result;
    }

    std::optional<ConstantValue> converted(const Cell& cell)
    {
        const Value& value = *dereference(cell);
        ConstantValue result;
        switch (value.kind)
        {
        case ValueKind::Void:
            return result;
        case ValueKind::Bool:
            result.kind = ConstantValue::Kind::Bool;
            result.magnitude = value.truth ? 1 : 0;
            return result;
        case ValueKind::Integer:
            result.kind = ConstantValue::Kind::Integer;
            result.negative = value.integer.negative;
            result.magnitude = value.integer.magnitude;
            return result;
        case ValueKind::Float:
            result.kind = ConstantValue::Kind::Float;
            result.real = value.floating;
            return result;
        case ValueKind::Char:
            result.kind = ConstantValue::Kind::Char;
            result.magnitude = value.character;
            return result;
        case ValueKind::Str:
            result.kind = ConstantValue::Kind::String;
            result.text = std::string(textView(value));
            return result;
        case ValueKind::Bytes:
            result.kind = ConstantValue::Kind::Sequence;
            for (const char symbol : textView(value))
            {
                ConstantValue byte;
                byte.kind = ConstantValue::Kind::Integer;
                byte.magnitude = static_cast<unsigned char>(symbol);
                result.items.push_back(std::move(byte));
            }
            return result;
        case ValueKind::Type:
            result.kind = ConstantValue::Kind::Type;
            result.text = machine.show(cell);
            return result;
        case ValueKind::Struct:
        case ValueKind::Tuple:
            result.kind = ConstantValue::Kind::Record;
            return items(std::move(result), value.items);
        case ValueKind::Enum:
            result.kind = ConstantValue::Kind::Variant;
            result.variant = value.variant;
            return items(std::move(result), value.items);
        case ValueKind::Optional:
            result.kind = ConstantValue::Kind::Variant;
            result.variant = value.items.empty() ? 0 : 1;
            return items(std::move(result), value.items);
        case ValueKind::Vector:
            result.kind = ConstantValue::Kind::Sequence;
            return items(std::move(result), value.items);
        case ValueKind::List:
        {
            result.kind = ConstantValue::Kind::Sequence;
            std::vector<Cell> elements;
            for (size_t index = 0; index < listLength(value); ++index)
            {
                elements.push_back(listElement(value, index));
            }
            return items(std::move(result), elements);
        }
        default:
            return std::nullopt;
        }
    }

    std::optional<ConstantValue> items(ConstantValue result, const std::vector<Cell>& cells)
    {
        for (const Cell& item : cells)
        {
            std::optional<ConstantValue> element = converted(item);
            if (!element)
            {
                return std::nullopt;
            }
            result.items.push_back(std::move(*element));
        }
        return result;
    }

    void remember(const Exhausted& failure)
    {
        ComptimeExhaustion converted{failure.budget, {}};
        for (const TraceFrame& frame : failure.trace)
        {
            converted.trace.push_back(ComptimeFrame{frame.function, frame.module, frame.offset});
        }
        exhaustion = std::move(converted);
        machine.reset();
    }

    TypePtr typeOf(const Cell& cell) const
    {
        const Value& value = *dereference(cell);
        if (value.kind != ValueKind::Type)
        {
            return unknownType();
        }
        if (value.decl != nullptr)
        {
            std::vector<TypePtr> arguments;
            if (const std::vector<Local>* bindings = machine.typeArgumentsOf(value.decl))
            {
                for (const Local& binding : *bindings)
                {
                    arguments.push_back(typeOf(binding.cell));
                }
            }
            else
            {
                for (const Cell& item : value.items)
                {
                    arguments.push_back(typeOf(item));
                }
            }
            arguments.resize(value.decl->parameters.size(), unknownType());
            return namedType(value.decl, std::move(arguments));
        }
        if (value.name == VECTOR_NAME)
        {
            auto vector = std::make_shared<Type>();
            vector->kind = TypeKind::Vector;
            vector->inner = builtinType(std::string(numberName(value.number)));
            vector->builtin = std::to_string(value.length);
            return vector;
        }
        return value.name.empty() || value.name == "?" ? unknownType() : builtinType(value.name);
    }

    Machine machine;
    std::optional<ComptimeExhaustion> exhaustion;
};

}

namespace
{

uint64_t chosenBudget = DEFAULT_COMPTIME_STEP_BUDGET;

}

uint64_t comptimeStepBudget()
{
    return chosenBudget;
}

void setComptimeStepBudget(uint64_t budget)
{
    chosenBudget = budget;
}

std::unique_ptr<ComptimeEvaluator> makeComptimeEvaluator(Program& program, Module& module, Declarations& declarations)
{
    return std::make_unique<InterpreterEvaluator>(program, module, declarations);
}

}
