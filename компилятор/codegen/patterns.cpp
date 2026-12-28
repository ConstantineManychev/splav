#include "codegen/emission.hpp"

#include <algorithm>

namespace splav::codegen
{

namespace
{

namespace arith = mlir::arith;
namespace llvmir = mlir::LLVM;

bool transparent(const tp::Node& pattern)
{
    return pattern.op == tp::Op::PatternBind || pattern.op == tp::Op::PatternAny;
}

}

bool Emitter::binds(const tp::Node& pattern)
{
    return pattern.op == tp::Op::PatternBind || std::any_of(pattern.children.begin(), pattern.children.end(), binds);
}

mlir::Value Emitter::conjunction(mlir::Value first, const std::function<mlir::Value()>& second)
{
    const mlir::Value result = allocateScalar(builder.getI1Type());
    store(first, result);
    when(first, [&]
    {
        const mlir::Value value = second();
        store(value, result);
    });
    return load(builder.getI1Type(), result);
}

mlir::Value Emitter::test(const tp::Node& pattern, mlir::Value address, const TypePtr& type)
{
    if (transparent(pattern))
    {
        return truth(true);
    }
    if (type && type->kind == TypeKind::Reference)
    {
        return test(pattern, load(pointerType(), address), type->inner);
    }
    switch (pattern.op)
    {
    case tp::Op::PatternLiteral:
    case tp::Op::PatternConstant:
    {
        if (type && type->kind == TypeKind::Str)
        {
            mlir::Value expected;
            if (pattern.op == tp::Op::PatternConstant)
            {
                expected = required(constants.at(pattern.text)->value);
            }
            else if (pattern.literal)
            {
                expected = stringLiteral(std::get<std::string>(pattern.literal->value));
            }
            else
            {
                return unsupported(pattern, "образец строки пока не поддерживается бэкендом");
            }
            return equalValues(address, expected, type, pattern.offset);
        }
        const mlir::Type scalar = type ? scalarType(type) : mlir::Type();
        if (!scalar || !llvm::isa<mlir::IntegerType>(scalar))
        {
            report(pattern.offset, "образец этого типа пока не поддерживается бэкендом");
            return truth(false);
        }
        const mlir::Value value = load(scalar, address);
        const auto bound = [&](const tp::Scalar& stored) -> mlir::Value
        {
            if (const bool* flag = std::get_if<bool>(&stored.value))
            {
                return integer(scalar, *flag ? 1 : 0);
            }
            if (const uint64_t* magnitude = std::get_if<uint64_t>(&stored.value))
            {
                return integer(scalar, stored.negative ? 0 - *magnitude : *magnitude);
            }
            report(pattern.offset, "образец этого вида пока не поддерживается бэкендом");
            return integer(scalar, 0);
        };
        if (pattern.op == tp::Op::PatternConstant)
        {
            const auto found = constants.find(pattern.text);
            if (found == constants.end())
            {
                return unsupported(pattern, "образец-константа пока не поддерживается бэкендом");
            }
            const mlir::Value expected = required(found->second->value);
            return compareScalars(tp::Operator::Equal, type, value, expected);
        }
        if (!pattern.literal)
        {
            report(pattern.offset, "образец этого вида пока не поддерживается бэкендом");
            return truth(false);
        }
        const mlir::Value first = bound(*pattern.literal);
        if (!pattern.upper)
        {
            return compareScalars(tp::Operator::Equal, type, value, first);
        }
        const mlir::Value above = compareScalars(tp::Operator::GreaterEqual, type, value, first);
        const mlir::Value below = compareScalars(
            pattern.inclusive ? tp::Operator::LessEqual : tp::Operator::Less, type, value, bound(*pattern.upper));
        return arith::AndIOp::create(builder, location, above, below);
    }
    case tp::Op::PatternVariant:
    {
        if (niche(type))
        {
            const mlir::Value pointer = load(pointerType(), address);
            const auto predicate = pattern.index == 0 ? llvmir::ICmpPredicate::eq : llvmir::ICmpPredicate::ne;
            mlir::Value matched = llvmir::ICmpOp::create(builder, location, predicate, pointer, null());
            if (!pattern.children.empty())
            {
                const tp::Node& inner = pattern.children.front();
                matched = conjunction(matched, [&] { return test(inner, address, type->inner); });
            }
            return matched;
        }
        const std::optional<Variants> shape = variants(type);
        if (!shape || pattern.index >= shape->payload.size())
        {
            report(pattern.offset, "образец варианта пока не поддерживается бэкендом");
            return truth(false);
        }
        mlir::Value matched = selects(address, *shape, pattern.index);
        for (size_t position = 0; position < pattern.children.size(); ++position)
        {
            const tp::Node& child = pattern.children[position];
            const bool labelled = child.op == tp::Op::Label;
            const size_t item = labelled ? child.index : position;
            if (item >= shape->payload[pattern.index].size())
            {
                continue;
            }
            const tp::Node& inner = labelled ? child.children.front() : child;
            matched = conjunction(matched, [&] {
                return test(
                    inner, at(address, shape->offsets[pattern.index][item]), shape->payload[pattern.index][item]);
            });
        }
        return matched;
    }
    case tp::Op::PatternStruct:
    {
        const tp::TypeEntry* info = entry(type);
        mlir::Value matched = truth(true);
        for (const tp::Node& child : pattern.children)
        {
            if (info == nullptr || child.op != tp::Op::Label || child.index >= info->fields.size())
            {
                return unsupported(pattern, "образец структуры пока не поддерживается бэкендом");
            }
            matched = conjunction(matched, [&]
            {
                return test(child.children.front(), fieldAddress(address, type, child.index, child.offset),
                    info->fields[child.index].type);
            });
        }
        return matched;
    }
    case tp::Op::PatternTuple:
    {
        if (!type || type->kind != TypeKind::Tuple)
        {
            return unsupported(pattern, "образец кортежа пока не поддерживается бэкендом");
        }
        const std::vector<uint64_t> offsets = tupleOffsets(type);
        mlir::Value matched = truth(true);
        for (size_t index = 0; index < pattern.children.size() && index < offsets.size(); ++index)
        {
            matched = conjunction(matched,
                [&] { return test(pattern.children[index], at(address, offsets[index]), type->arguments[index]); });
        }
        return matched;
    }
    case tp::Op::PatternOr:
    {
        mlir::Value matched = truth(false);
        for (const tp::Node& alternative : pattern.children)
        {
            const mlir::Value next = test(alternative, address, type);
            matched = arith::OrIOp::create(builder, location, matched, next);
        }
        return matched;
    }
    default:
        report(pattern.offset, "образец пока не поддерживается бэкендом");
        return truth(false);
    }
}

void Emitter::assignPart(const tp::Node& place, mlir::Value source, const TypePtr& type)
{
    const mlir::Value destination = address(place);
    if (isVoid(place.type) || terminated())
    {
        return;
    }
    if (type && type->kind == TypeKind::Reference && place.type->kind != TypeKind::Reference)
    {
        source = load(pointerType(), source);
    }
    storeValue(destination, loadValue(source, place.type, place.offset), place.type);
}

void Emitter::bind(const tp::Node& pattern, mlir::Value address, const TypePtr& type)
{
    if (pattern.op == tp::Op::PatternAny)
    {
        return;
    }
    if (isPlace(pattern))
    {
        assignPart(pattern, address, type);
        return;
    }
    if (pattern.op == tp::Op::PatternBind)
    {
        const TypePtr local = current->locals[pattern.index].type;
        if (isVoid(local))
        {
            return;
        }
        if (isClosureReference(local) && type && type->kind == TypeKind::Function)
        {
            const mlir::Value bound =
                closureValue(functionAddress(adapter(type, pattern.offset)), load(pointerType(), address));
            storeValue(slot(pattern.index, pattern.offset), bound, local);
            return;
        }
        const bool referring = local && local->kind == TypeKind::Reference;
        const bool referenced = type && type->kind == TypeKind::Reference;
        if (referring && type && sameType(local->inner, type))
        {
            store(address, slot(pattern.index, pattern.offset));
            return;
        }
        if (referenced && !referring)
        {
            address = load(pointerType(), address);
        }
        const mlir::Value value = loadValue(address, local, pattern.offset);
        storeValue(slot(pattern.index, pattern.offset), value, local);
        return;
    }
    if (type && type->kind == TypeKind::Reference)
    {
        bind(pattern, load(pointerType(), address), type->inner);
        return;
    }
    switch (pattern.op)
    {
    case tp::Op::PatternVariant:
    {
        if (niche(type))
        {
            if (!pattern.children.empty())
            {
                bind(pattern.children.front(), address, type->inner);
            }
            return;
        }
        const std::optional<Variants> shape = variants(type);
        for (size_t position = 0; shape && position < pattern.children.size(); ++position)
        {
            const tp::Node& child = pattern.children[position];
            const bool labelled = child.op == tp::Op::Label;
            const size_t item = labelled ? child.index : position;
            if (item < shape->payload[pattern.index].size())
            {
                bind(labelled ? child.children.front() : child, at(address, shape->offsets[pattern.index][item]),
                    shape->payload[pattern.index][item]);
            }
        }
        return;
    }
    case tp::Op::PatternStruct:
    {
        const tp::TypeEntry* info = entry(type);
        for (const tp::Node& child : pattern.children)
        {
            if (info != nullptr && child.op == tp::Op::Label && child.index < info->fields.size())
            {
                bind(child.children.front(), fieldAddress(address, type, child.index, child.offset),
                    info->fields[child.index].type);
            }
        }
        return;
    }
    case tp::Op::PatternTuple:
    {
        const std::vector<uint64_t> offsets =
            type && type->kind == TypeKind::Tuple ? tupleOffsets(type) : std::vector<uint64_t>();
        for (size_t index = 0; index < pattern.children.size() && index < offsets.size(); ++index)
        {
            bind(pattern.children[index], at(address, offsets[index]), type->arguments[index]);
        }
        return;
    }
    case tp::Op::PatternOr:
    {
        if (!binds(pattern))
        {
            return;
        }
        const mlir::Value bound = allocateScalar(builder.getI1Type());
        store(truth(false), bound);
        for (const tp::Node& alternative : pattern.children)
        {
            const mlir::Value free =
                arith::XOrIOp::create(builder, location, load(builder.getI1Type(), bound), truth(true));
            const mlir::Value chosen = conjunction(free, [&] { return test(alternative, address, type); });
            when(chosen, [&]
            {
                bind(alternative, address, type);
                store(truth(true), bound);
            });
        }
        return;
    }
    case tp::Op::PatternLiteral:
    case tp::Op::PatternConstant:
        return;
    default:
        report(pattern.offset, "цель разбора пока не поддерживается бэкендом");
        return;
    }
}

std::optional<mlir::Value> Emitter::match(const tp::Node& node)
{
    const tp::Node& scrutinee = node.children.front();
    const TypePtr type = scrutinee.type;
    const mlir::Value subject =
        isPlace(scrutinee) ? address(scrutinee) : temporary(required(scrutinee), type, scrutinee.offset);
    if (terminated())
    {
        return std::nullopt;
    }
    mlir::Value result;
    if (!isVoid(node.type))
    {
        result = allocate(node.type, node.offset);
    }
    const mlir::Value done = allocateScalar(builder.getI1Type());
    store(truth(false), done);
    for (size_t position = 1; position < node.children.size(); ++position)
    {
        const tp::Node& arm = node.children[position];
        const tp::Node& pattern = arm.children.front();
        const tp::Node& body = arm.children.back();
        const mlir::Value open = arith::XOrIOp::create(builder, location, load(builder.getI1Type(), done), truth(true));
        const auto run = [&]
        {
            store(truth(true), done);
            if (isVoid(node.type))
            {
                statement(body);
                return;
            }
            const std::optional<mlir::Value> value = expression(body);
            if (value && !terminated())
            {
                storeValue(result, *value, node.type);
            }
        };
        when(open, [&]
        {
            const mlir::Value matched = test(pattern, subject, type);
            when(matched, [&]
            {
                bind(pattern, subject, type);
                if (!arm.guarded)
                {
                    run();
                    return;
                }
                const mlir::Value guard = required(arm.children[1]);
                when(guard, run);
            });
        });
    }
    if (node.type && node.type->kind == TypeKind::Never)
    {
        diverge();
        return std::nullopt;
    }
    if (!result)
    {
        return std::nullopt;
    }
    if (isAggregate(node.type))
    {
        return result;
    }
    return load(requiredType(node.type, node.offset), result);
}

mlir::Value Emitter::matches(const tp::Node& node)
{
    const tp::Node& scrutinee = node.children.front();
    const tp::Node& pattern = node.children.back();
    const TypePtr type = scrutinee.type;
    const mlir::Value subject =
        isPlace(scrutinee) ? address(scrutinee) : temporary(required(scrutinee), type, scrutinee.offset);
    const mlir::Value matched = test(pattern, subject, type);
    if (binds(pattern))
    {
        when(matched, [&] { bind(pattern, subject, type); });
    }
    return matched;
}

void Emitter::destructure(const tp::Node& node)
{
    const tp::Node& source = node.children.front();
    const mlir::Value value = temporary(required(source), source.type, source.offset);
    if (!terminated())
    {
        bind(node.children.back(), value, source.type);
    }
}

}
