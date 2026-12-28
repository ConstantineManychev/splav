#include "codegen/emission.hpp"

#include "dialect/splav_ops.hpp"

namespace splav::codegen
{

namespace
{

namespace arith = mlir::arith;
namespace llvmir = mlir::LLVM;

}

void Emitter::block(const tp::Node& node)
{
    if (node.op != tp::Op::Block)
    {
        statement(node);
        return;
    }
    for (const tp::Node& child : node.children)
    {
        statement(child);
        if (terminated())
        {
            return;
        }
    }
    cleanups(node.cleanup);
}

void Emitter::cleanups(const std::vector<uint32_t>& ids)
{
    for (const uint32_t id : ids)
    {
        const tp::Cleanup& cleanup = current->cleanups[id];
        if (cleanup.kind == tp::CleanupKind::Deferred)
        {
            statement(cleanup.body);
        }
        else if (const auto region = regionCleanups.find(id); region != regionCleanups.end())
        {
            dialect::RegionReleaseOp::create(builder, location, region->second);
        }
        else
        {
            report(cleanup.body.offset, "этот регион пока не поддерживается бэкендом");
        }
        if (terminated())
        {
            return;
        }
    }
}

void Emitter::statement(const tp::Node& node)
{
    if (terminated())
    {
        return;
    }
    switch (node.op)
    {
    case tp::Op::Block:
        block(node);
        break;
    case tp::Op::Let:
    {
        const TypePtr type = current->locals[node.index].type;
        if (node.children.empty())
        {
            if (!isVoid(type))
            {
                zeroBytes(slot(node.index, node.offset), layout(type).size);
            }
            break;
        }
        if (isVoid(node.children.front().type))
        {
            expression(node.children.front());
            break;
        }
        const mlir::Value value = required(node.children.front());
        if (!terminated())
        {
            storeValue(slot(node.index, node.offset), value, type);
        }
        break;
    }
    case tp::Op::Assign:
    {
        const mlir::Value destination = address(node.children[0]);
        const mlir::Value value = required(node.children[1]);
        if (!terminated() && !isVoid(node.children[0].type))
        {
            storeValue(destination, value, node.children[0].type);
        }
        break;
    }
    case tp::Op::CompoundAssign:
    {
        const tp::Node& target = node.children[0];
        const mlir::Value destination = address(target);
        const mlir::Value right = required(node.children[1]);
        if (target.type && target.type->kind == TypeKind::Vector)
        {
            if (!terminated())
            {
                const mlir::Value result =
                    vectorArithmetic(node, target.type, destination, target.type, right, node.children[1].type);
                copyBytes(destination, result, layout(target.type).size);
            }
            break;
        }
        const mlir::Value left = load(requiredType(target.type, target.offset), destination);
        store(isFloat(target.type) ? floatArithmetic(node, left, right)
                                   : arithmetic(node, target.type, node.children[1].type, left, right),
            destination);
        break;
    }
    case tp::Op::Destructure:
        destructure(node);
        break;
    case tp::Op::Evaluate:
    case tp::Op::Discard:
        statement(node.children.front());
        break;
    case tp::Op::Return:
        returning(node);
        break;
    case tp::Op::Break:
    case tp::Op::Continue:
        jump(node);
        break;
    case tp::Op::If:
        conditional(node);
        break;
    case tp::Op::While:
        whileLoop(node);
        break;
    case tp::Op::ForRange:
        rangeLoop(node);
        break;
    case tp::Op::ForEach:
        elementLoop(node);
        break;
    case tp::Op::ForNext:
        iteratorLoop(node);
        break;
    case tp::Op::Region:
        regionBlock(node);
        break;
    case tp::Op::Defer:
        break;
    case tp::Op::Unsafe:
    case tp::Op::Scope:
        for (const tp::Node& child : node.children)
        {
            statement(child);
        }
        break;
    default:
        expression(node);
        break;
    }
}

void Emitter::returning(const tp::Node& node)
{
    std::optional<mlir::Value> result;
    if (!node.children.empty())
    {
        result = expression(node.children.front());
    }
    leave(result, node.cleanup);
}

void Emitter::leave(std::optional<mlir::Value> result, const std::vector<uint32_t>& ids)
{
    if (terminated())
    {
        return;
    }
    cleanups(ids);
    if (terminated())
    {
        return;
    }
    if (resultAddress)
    {
        if (result)
        {
            copyBytes(resultAddress, *result, layout(returnType).size);
        }
        dialect::ReturnOp::create(builder, location, mlir::ValueRange());
        return;
    }
    if (isVoid(returnType))
    {
        dialect::ReturnOp::create(builder, location, mlir::ValueRange());
        return;
    }
    if (!result)
    {
        llvmir::UnreachableOp::create(builder, location);
        return;
    }
    dialect::ReturnOp::create(builder, location, mlir::ValueRange{*result});
}

void Emitter::jump(const tp::Node& node)
{
    cleanups(node.cleanup);
    if (terminated())
    {
        return;
    }
    uint32_t depth = 0;
    for (auto loop = loops.rbegin(); loop != loops.rend(); ++loop, ++depth)
    {
        if (node.text.empty() || loop->label == node.text)
        {
            if (node.op == tp::Op::Break)
            {
                dialect::BreakOp::create(builder, location, depth);
            }
            else
            {
                dialect::ContinueOp::create(builder, location, depth);
            }
            return;
        }
    }
    report(node.offset, "выход из цикла без цикла");
}

bool Emitter::inside(mlir::Region& region, const std::function<void()>& fill)
{
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToStart(&region.emplaceBlock());
    fill();
    if (terminated())
    {
        return false;
    }
    dialect::YieldOp::create(builder, location);
    return true;
}

void Emitter::branch(mlir::Value condition, const std::function<void()>& then, const std::function<void()>& otherwise)
{
    auto operation = dialect::IfOp::create(builder, location, condition);
    const bool first = inside(operation.getThenRegion(), then);
    const bool second = inside(operation.getElseRegion(), otherwise);
    if (!first && !second)
    {
        llvmir::UnreachableOp::create(builder, location);
    }
}

void Emitter::when(mlir::Value condition, const std::function<void()>& then)
{
    branch(condition, then, [] {});
}

void Emitter::conditional(const tp::Node& node)
{
    const mlir::Value condition = required(node.children[0]);
    if (terminated())
    {
        return;
    }
    branch(condition, [&] { block(node.children[1]); }, [&]
    {
        if (node.children.size() > 2)
        {
            statement(node.children[2]);
        }
    });
}

void Emitter::whileLoop(const tp::Node& node)
{
    auto operation = dialect::LoopOp::create(builder, location);
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(&operation.getCondition().emplaceBlock());
        const mlir::Value condition = required(node.children[0]);
        dialect::ConditionOp::create(builder, location, condition);
    }
    loops.push_back(Loop{node.text});
    inside(operation.getBody(), [&] { block(node.children[1]); });
    loops.pop_back();
    inside(operation.getStep(), [] {});
}

void Emitter::countedLoop(const std::string& label, mlir::Value first, mlir::Value last, const TypePtr& type,
    bool inclusive, const std::function<void(mlir::Value)>& body)
{
    const mlir::Type counted = first.getType();
    const mlir::Value counter = allocateScalar(counted);
    store(first, counter);
    const bool negative = isSigned(type);
    const auto less = negative ? arith::CmpIPredicate::slt : arith::CmpIPredicate::ult;
    const auto notGreater = negative ? arith::CmpIPredicate::sle : arith::CmpIPredicate::ule;
    mlir::Value alive;
    if (inclusive)
    {
        alive = allocateScalar(builder.getI1Type());
        store(arith::CmpIOp::create(builder, location, notGreater, first, last), alive);
    }
    auto operation = dialect::LoopOp::create(builder, location);
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(&operation.getCondition().emplaceBlock());
        const mlir::Value condition = inclusive
            ? load(builder.getI1Type(), alive)
            : arith::CmpIOp::create(builder, location, less, load(counted, counter), last).getResult();
        dialect::ConditionOp::create(builder, location, condition);
    }
    loops.push_back(Loop{label});
    inside(operation.getBody(), [&] { body(load(counted, counter)); });
    loops.pop_back();
    inside(operation.getStep(), [&]
    {
        const auto advance = [&]
        {
            const mlir::Value next =
                arith::AddIOp::create(builder, location, load(counted, counter), integer(counted, 1));
            store(next, counter);
        };
        if (!inclusive)
        {
            advance();
            return;
        }
        const mlir::Value finished =
            arith::CmpIOp::create(builder, location, arith::CmpIPredicate::eq, load(counted, counter), last);
        branch(finished, [&] { store(truth(false), alive); }, advance);
    });
}

void Emitter::rangeLoop(const tp::Node& node)
{
    const tp::Node& range = node.children.front();
    if (range.op != tp::Op::Range || range.children.size() != 2 || node.children.size() < 2)
    {
        unsupported(node, "цикл по значению-диапазону пока не поддерживается бэкендом");
        return;
    }
    const tp::Node* pattern = node.children.size() > 2 ? &node.children[1] : nullptr;
    const TypePtr element = range.children[0].type;
    const mlir::Value first = required(range.children[0]);
    const mlir::Value last = required(range.children[1]);
    countedLoop(node.text, first, last, element, range.inclusive, [&](mlir::Value counter)
    {
        if (pattern != nullptr)
        {
            const mlir::Value holder = temporary(counter, element, pattern->offset);
            bind(*pattern, holder, element);
        }
        block(node.children.back());
    });
}

void Emitter::elementLoop(const tp::Node& node)
{
    const tp::Node& source = node.children.front();
    if (!isSequence(source.type) || node.children.size() < 2)
    {
        unsupported(node, "цикл по этому значению пока не поддерживается бэкендом");
        return;
    }
    const TypePtr element = source.type->inner;
    const auto [data, count] = sequence(source);
    const tp::Node* pattern = node.children.size() > 2 ? &node.children[1] : nullptr;
    countedLoop(node.text, word(0), count, builtinType("разм"), false, [&](mlir::Value index)
    {
        if (pattern != nullptr)
        {
            const mlir::Value bytes = arith::MulIOp::create(builder, location, index, word(stride(element)));
            bind(*pattern, at(data, bytes), element);
        }
        block(node.children.back());
    });
}

bool Emitter::enumerationLoop(const tp::Node& node)
{
    const tp::Node& iterator = node.children[0];
    if (iterator.children.size() != 1 || iterator.children[0].op != tp::Op::Intrinsic
        || iterator.children[0].text != "перечислить")
    {
        return false;
    }
    const tp::Node& source = iterator.children[0].children.front();
    const TypePtr optional = node.children[1].type;
    if (!isSequence(source.type) || !optional || !optional->inner || optional->inner->kind != TypeKind::Tuple)
    {
        return false;
    }
    const TypePtr item = optional->inner;
    const std::vector<uint64_t> offsets = tupleOffsets(item);
    const auto [data, count] = sequence(source);
    const mlir::Value holder = allocate(item, node.offset);
    countedLoop(node.text, word(0), count, builtinType("разм"), false, [&](mlir::Value index)
    {
        if (node.children.size() > 3)
        {
            const mlir::Value bytes = arith::MulIOp::create(builder, location, index, word(stride(source.type->inner)));
            store(index, at(holder, offsets[0]));
            store(at(data, bytes), at(holder, offsets[1]));
            bind(node.children[2], holder, item);
        }
        block(node.children.back());
    });
    return true;
}

void Emitter::iteratorLoop(const tp::Node& node)
{
    if (node.children.size() < 3)
    {
        unsupported(node, "этот итератор пока не поддерживается бэкендом");
        return;
    }
    if (enumerationLoop(node))
    {
        return;
    }
    statement(node.children[0]);
    if (terminated())
    {
        return;
    }
    const tp::Node& next = node.children[1];
    const TypePtr optional = next.type;
    const bool pointer = niche(optional);
    const std::optional<Variants> shape = variants(optional);
    if (!pointer && !shape)
    {
        unsupported(node, "этот итератор пока не поддерживается бэкендом");
        return;
    }
    const mlir::Value holder = allocateScalar(pointerType());
    auto operation = dialect::LoopOp::create(builder, location);
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(&operation.getCondition().emplaceBlock());
        const mlir::Value value = required(next);
        store(value, holder);
        mlir::Value present;
        if (pointer)
        {
            present = llvmir::ICmpOp::create(builder, location, llvmir::ICmpPredicate::ne, value, null());
        }
        else
        {
            present = arith::CmpIOp::create(builder, location, arith::CmpIPredicate::ne,
                load(builder.getI8Type(), value), integer(builder.getI8Type(), 0));
        }
        dialect::ConditionOp::create(builder, location, present);
    }
    loops.push_back(Loop{node.text});
    inside(operation.getBody(), [&]
    {
        if (node.children.size() > 3)
        {
            const mlir::Value item = pointer ? holder : at(load(pointerType(), holder), shape->offsets[1][0]);
            bind(node.children[2], item, optional->inner);
        }
        block(node.children.back());
    });
    loops.pop_back();
    inside(operation.getStep(), [] {});
}

void Emitter::regionBlock(const tp::Node& node)
{
    const mlir::Value region = dialect::RegionCreateOp::create(builder, location, pointerType());
    for (uint32_t id = 0; id < current->cleanups.size(); ++id)
    {
        const tp::Cleanup& cleanup = current->cleanups[id];
        if (cleanup.kind == tp::CleanupKind::EndRegion && cleanup.body.offset == node.offset)
        {
            regionCleanups[id] = region;
        }
    }
    regions.push_back(region);
    if (!node.children.empty())
    {
        statement(node.children.back());
    }
    regions.pop_back();
}

}
