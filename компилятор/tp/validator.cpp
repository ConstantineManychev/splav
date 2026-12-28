#include "tp/validator.hpp"
#include "tp/constants.hpp"

#include <algorithm>
#include <map>
#include <string_view>

namespace splav::tp
{

namespace
{

constexpr std::string_view OPTIONAL_PAYLOAD = "Есть";

bool complete(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Unknown:
    case TypeKind::Parameter:
    case TypeKind::LiteralInteger:
    case TypeKind::LiteralFloat:
        return false;
    case TypeKind::Meta:
        return true;
    default:
        break;
    }
    if (type->inner && !complete(type->inner))
    {
        return false;
    }
    return std::all_of(type->arguments.begin(), type->arguments.end(), complete);
}

bool never(const TypePtr& type)
{
    return type && type->kind == TypeKind::Never;
}

class Validator
{
public:
    explicit Validator(const Program& checked) : program(checked)
    {
        for (const Function& function : program.functions)
        {
            functions[function.name] = &function;
        }
        for (const TypeEntry& type : program.types)
        {
            types[type.name] = &type;
        }
    }

    std::vector<Violation> run()
    {
        for (const Function& function : program.functions)
        {
            checkFunction(function);
        }
        for (const Constant& constant : program.constants)
        {
            current = constant.name;
            module = constant.module;
            locals = &constant.locals;
            result = constant.type;
            checkNode(constant.value);
            expect(constant.value, constant.type, "значение `конст`");
        }
        return std::move(violations);
    }

private:
    void report(const Node& node, std::string message)
    {
        violations.push_back(Violation{current, module, node.offset, std::move(message)});
    }

    void expect(const Node& node, const TypePtr& wanted, std::string_view role)
    {
        if (!complete(wanted) || !complete(node.type) || never(node.type) || sameType(node.type, wanted))
        {
            return;
        }
        report(node, std::string(role) + ": ожидался `" + typeName(wanted) + "`, а `" + typeName(node.type) + "`");
    }

    void checkFunction(const Function& function)
    {
        current = function.name;
        module = function.module;
        locals = &function.locals;
        result = function.result;
        Node header;
        if (!complete(function.result))
        {
            report(header, "тип результата неизвестен: " + typeName(function.result));
        }
        for (const Local& local : function.locals)
        {
            if (!complete(local.type))
            {
                report(header, "тип `" + local.name + "` неизвестен: " + typeName(local.type));
            }
        }
        if (function.external)
        {
            return;
        }
        checkNode(function.body);
        for (const Cleanup& cleanup : function.cleanups)
        {
            checkNode(cleanup.body);
        }
        cleanups = &function.cleanups;
        checkCleanups(function.body);
    }

    void checkCleanups(const Node& node)
    {
        for (const uint32_t id : node.cleanup)
        {
            if (id >= cleanups->size())
            {
                report(node, "несуществующее действие очистки");
            }
        }
        for (const Node& child : node.children)
        {
            checkCleanups(child);
        }
    }

    void checkNode(const Node& node)
    {
        if (node.op == Op::Error)
        {
            report(node, "узел-ошибка: " + node.text);
            return;
        }
        if (!complete(node.type))
        {
            report(node, "неизвестный тип `" + typeName(node.type) + "` у `" + opName(node.op) + "`");
        }
        const TypePtr enclosing = result;
        if (node.op == Op::Closure)
        {
            const TypePtr function = stripReferences(node.type);
            result = function && function->kind == TypeKind::Function ? function->inner : unknownType();
        }
        for (const Node& child : node.children)
        {
            checkNode(child);
        }
        result = enclosing;
        checkOperands(node);
    }

    const TypeEntry* entryOf(const TypePtr& type) const
    {
        const auto found = types.find(typeName(type));
        return found == types.end() ? nullptr : found->second;
    }

    void checkOperands(const Node& node)
    {
        const std::vector<Node>& children = node.children;
        switch (node.op)
        {
        case Op::Let:
            if (node.index >= locals->size())
            {
                report(node, "привязка без локального");
            }
            else if (!children.empty())
            {
                expect(children.front(), (*locals)[node.index].type, "значение привязки");
            }
            return;
        case Op::Try:
            checkTry(node);
            break;
        case Op::Field:
            checkField(node);
            return;
        case Op::Element:
            checkElement(node);
            return;
        case Op::Length:
            checkLength(node);
            return;
        case Op::Slice:
            checkSlice(node);
            return;
        case Op::Static:
            checkStatic(node);
            return;
        case Op::Literal:
        case Op::PatternLiteral:
            if (!node.literal)
            {
                report(node, "литерал без значения");
            }
            break;
        case Op::Local:
            if (node.index >= locals->size())
            {
                report(node, "неизвестное локальное");
            }
            else
            {
                expect(node, (*locals)[node.index].type, "локальное");
            }
            return;
        case Op::Assign:
            if (children.size() == 2)
            {
                expect(children[1], children[0].type, "присваиваемое значение");
            }
            return;
        case Op::Return:
            if (!children.empty())
            {
                expect(children.front(), result, "возвращаемое значение");
            }
            else if (complete(result) && result->kind != TypeKind::Void)
            {
                report(node, "`возврат` без значения");
            }
            return;
        case Op::If:
        case Op::While:
            if (!children.empty())
            {
                expect(children.front(), builtinType("бул"), "условие");
            }
            return;
        case Op::And:
        case Op::Or:
        case Op::Not:
            for (const Node& child : children)
            {
                expect(child, builtinType("бул"), "операнд логики");
            }
            return;
        case Op::Array:
        case Op::Vector:
            for (const Node& child : children)
            {
                expect(child, node.type->inner, "элемент");
            }
            return;
        case Op::Struct:
            checkStruct(node);
            return;
        case Op::Variant:
            checkVariant(node);
            return;
        case Op::Call:
            checkCall(node);
            return;
        case Op::CallValue:
            checkValueCall(node);
            return;
        case Op::Binary:
            checkBinary(node);
            return;
        case Op::Compare:
            if (children.size() == 2)
            {
                expect(children[1], children[0].type, "правая часть сравнения");
            }
            return;
        case Op::Match:
            checkMatch(node);
            return;
        default:
            return;
        }
    }

    void checkStruct(const Node& node)
    {
        const TypeEntry* entry = entryOf(node.type);
        if (entry == nullptr)
        {
            report(node, "нет описания типа `" + typeName(node.type) + "`");
            return;
        }
        for (const Node& field : node.children)
        {
            if (field.op == Op::Label && field.index < entry->fields.size())
            {
                expect(field, entry->fields[field.index].type, "поле литерала");
            }
        }
        if (node.children.size() != entry->fields.size())
        {
            report(node, "в литерале не все поля");
        }
    }

    void checkVariant(const Node& node)
    {
        std::vector<TypePtr> payload;
        if (node.type->kind == TypeKind::Optional)
        {
            if (node.text == OPTIONAL_PAYLOAD)
            {
                payload.push_back(node.type->inner);
            }
        }
        else if (const TypeEntry* entry = entryOf(node.type); entry != nullptr && node.index < entry->variants.size())
        {
            payload = entry->variants[node.index].payload;
        }
        else
        {
            report(node, "неизвестный вариант `" + node.text + "`");
            return;
        }
        const bool unit = node.children.empty() && payload.size() == 1 && payload.front()->kind == TypeKind::Void;
        if (payload.size() != node.children.size() && !unit)
        {
            report(node, "число значений варианта `" + node.text + "` не совпадает с нагрузкой");
            return;
        }
        for (size_t index = 0; index < node.children.size(); ++index)
        {
            expect(node.children[index], payload[index], "нагрузка варианта");
        }
    }

    void checkCall(const Node& node)
    {
        const auto found = functions.find(node.text);
        if (found == functions.end())
        {
            report(node, "вызов неизвестной функции `" + node.text + "`");
            return;
        }
        const Function& callee = *found->second;
        const size_t wanted = callee.parameters.size();
        if (node.children.size() < wanted || (node.children.size() > wanted && !callee.external))
        {
            report(node,
                "у `" + node.text + "` параметров " + std::to_string(wanted) + ", а аргументов "
                    + std::to_string(node.children.size()));
            return;
        }
        for (size_t index = 0; index < wanted; ++index)
        {
            const TypePtr& parameter = callee.locals[callee.parameters[index]].type;
            const bool boxed =
                callee.builtin && parameter && parameter->kind == TypeKind::Named && parameter->builtin == "дин";
            if (!boxed)
            {
                expect(node.children[index], parameter, "аргумент");
            }
        }
        expect(node, callee.result, "результат вызова");
    }

    void checkValueCall(const Node& node)
    {
        if (node.children.empty())
        {
            report(node, "вызов без цели");
            return;
        }
        const TypePtr function = node.children.front().type;
        if (!function || function->kind != TypeKind::Function)
        {
            report(node, "вызывают не функцию");
            return;
        }
        for (size_t index = 0; index < function->arguments.size() && index + 1 < node.children.size(); ++index)
        {
            expect(node.children[index + 1], function->arguments[index], "аргумент");
        }
    }

    static bool sequence(const TypePtr& type)
    {
        return type
            && (type->kind == TypeKind::Array || type->kind == TypeKind::Slice || type->kind == TypeKind::Vector);
    }

    void checkField(const Node& node)
    {
        if (node.children.size() != 1)
        {
            report(node, "обращение к полю без объекта");
            return;
        }
        const TypePtr object = node.children.front().type;
        if (object && object->kind == TypeKind::Tuple && node.index < object->arguments.size())
        {
            expect(node, object->arguments[node.index], "поле кортежа");
            return;
        }
        if (object && object->kind == TypeKind::Vector)
        {
            expect(node, object->inner, "компонент вектора");
            return;
        }
        const TypeEntry* entry = object ? entryOf(object) : nullptr;
        if (entry == nullptr || node.index >= entry->fields.size())
        {
            report(node, "нет поля у `" + typeName(object) + "`");
            return;
        }
        expect(node, entry->fields[node.index].type, "поле");
    }

    void checkElement(const Node& node)
    {
        if (node.children.size() != 2 || !sequence(node.children.front().type))
        {
            report(node, "индексация не массива и не среза");
            return;
        }
        expect(node, node.children.front().type->inner, "элемент");
        expect(node.children.back(), builtinType("разм"), "индекс");
    }

    void checkLength(const Node& node)
    {
        if (node.children.size() != 1 || !sequence(node.children.front().type))
        {
            report(node, "длина не массива и не среза");
            return;
        }
        expect(node, builtinType("разм"), "длина");
    }

    void checkSlice(const Node& node)
    {
        if (node.children.empty() || !sequence(node.children.front().type) || node.type->kind != TypeKind::Slice)
        {
            report(node, "срез не массива и не среза");
            return;
        }
        if (!sameType(node.type->inner, node.children.front().type->inner))
        {
            report(node, "элементы среза другого типа");
        }
        for (size_t index = 1; index < node.children.size(); ++index)
        {
            expect(node.children[index], builtinType("разм"), "граница среза");
        }
    }

    void checkStatic(const Node& node)
    {
        const bool slice = node.type->kind == TypeKind::Slice;
        if (!slice && !isGrowableArray(node.type))
        {
            report(node, "данные не массив и не срез");
            return;
        }
        const TypePtr element = slice ? node.type->inner : node.type->arguments.front();
        for (const Node& child : node.children)
        {
            expect(child, element, "элемент данных");
        }
    }

    void checkTry(const Node& node)
    {
        if (node.children.size() != 1 || result == nullptr)
        {
            report(node, "`попытка` без операнда или вне функции");
            return;
        }
        const TypeEntry* source = entryOf(node.children.front().type);
        const TypeEntry* target = entryOf(result);
        if (source == nullptr || target == nullptr || source->variants.size() != 2 || target->variants.size() != 2
            || source->variants[1].payload.size() != 1 || target->variants[1].payload.size() != 1)
        {
            report(node, "`попытка` не над `Итог`");
            return;
        }
        const TypePtr failure = source->variants[1].payload.front();
        const TypePtr expected = target->variants[1].payload.front();
        if (failure->kind == TypeKind::Never || sameType(failure, expected))
        {
            return;
        }
        const TypeEntry* wrapper = entryOf(expected);
        if (wrapper == nullptr || node.wrapper >= wrapper->variants.size()
            || wrapper->variants[node.wrapper].payload.size() != 1
            || !sameType(wrapper->variants[node.wrapper].payload.front(), failure))
        {
            report(node, "`попытка` не находит вариант для ошибки типа " + typeName(failure));
        }
    }

    void checkBinary(const Node& node)
    {
        if (node.children.size() != 2)
        {
            report(node, "у операции не два операнда");
            return;
        }
        const Node& left = node.children[0];
        const Node& right = node.children[1];
        if (node.operation == Operator::ShiftLeft || node.operation == Operator::ShiftRight)
        {
            expect(left, node.type, "операнд сдвига");
            return;
        }
        if (node.operation == Operator::CheckedAdd || node.operation == Operator::CheckedSubtract
            || node.operation == Operator::CheckedMultiply)
        {
            return;
        }
        if (node.type->kind == TypeKind::Vector)
        {
            for (const Node* operand : {&left, &right})
            {
                if (operand->type->kind != TypeKind::Vector)
                {
                    expect(*operand, node.type->inner, "скаляр при векторе");
                }
                else
                {
                    expect(*operand, node.type, "вектор");
                }
            }
            return;
        }
        expect(left, node.type, "левый операнд");
        expect(right, node.type, "правый операнд");
    }

    void checkMatch(const Node& node)
    {
        if (node.incomplete)
        {
            report(node, "`выбор` неполный");
        }
        if (node.type->kind == TypeKind::Void || never(node.type))
        {
            return;
        }
        for (const Node& arm : node.children)
        {
            if (arm.op == Op::Arm && !arm.children.empty() && arm.children.back().op != Op::Block)
            {
                expect(arm.children.back(), node.type, "значение ветви");
            }
        }
    }

    const Program& program;
    std::map<std::string, const Function*> functions;
    std::map<std::string, const TypeEntry*> types;
    std::vector<Violation> violations;
    std::string current;
    std::string module;
    const std::vector<Local>* locals = nullptr;
    const std::vector<Cleanup>* cleanups = nullptr;
    TypePtr result;
};

}

std::vector<Violation> validate(const Program& program)
{
    return Validator(program).run();
}

}
