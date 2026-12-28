#include "codegen/emission.hpp"

#include "codegen/mangle.hpp"
#include "dialect/splav_ops.hpp"

#include <algorithm>

namespace splav::codegen
{

namespace
{

namespace func = mlir::func;
namespace llvmir = mlir::LLVM;

constexpr std::string_view REGION_METHODS = "ядро.прелюдия::Регион.";
constexpr uint64_t CODE_OFFSET = 0;
constexpr uint64_t ENVIRONMENT_OFFSET = 8;

}

bool Emitter::needsRegion(const tp::Node& node) const
{
    if (node.op == tp::Op::Region)
    {
        return false;
    }
    if (node.op == tp::Op::Call)
    {
        const auto found = functions.find(node.text);
        if (found != functions.end()
            && (found->second->regionParameter || found->second->name.starts_with(REGION_METHODS)))
        {
            return true;
        }
    }
    if (node.op == tp::Op::Closure && node.copiesCaptures)
    {
        return true;
    }
    return std::any_of(
        node.children.begin(), node.children.end(), [this](const tp::Node& child) { return needsRegion(child); });
}

Environment Emitter::environment(const tp::Node& node) const
{
    Environment plan;
    plan.region = !regions.empty() && !node.children.empty() && needsRegion(node.children.back());
    std::vector<Layout> shapes;
    for (const uint32_t id : node.captures)
    {
        const tp::Local& local = current->locals[id];
        const bool reference = local.type && local.type->kind == TypeKind::Reference;
        const bool copied = node.copiesCaptures || (!local.mutableBinding && reference);
        plan.captures.push_back(Capture{id, copied, 0});
        shapes.push_back(copied ? layout(local.type) : Layout{8, 8});
    }
    if (plan.region)
    {
        shapes.push_back(Layout{8, 8});
    }
    const Placement placed = recordPlacement(RecordShape{}, std::move(shapes));
    for (size_t index = 0; index < plan.captures.size(); ++index)
    {
        plan.captures[index].offset = placed.offsets[index];
    }
    if (plan.region)
    {
        plan.regionOffset = placed.offsets.back();
    }
    plan.layout = placed.layout;
    if (plan.captures.size() == 1 && plan.captures.front().copied && !plan.region)
    {
        const TypePtr& type = current->locals[plan.captures.front().local].type;
        plan.direct = type && type->kind == TypeKind::Reference && !isAggregate(type);
    }
    return plan;
}

mlir::FunctionType Emitter::signatureType(const TypePtr& signature, bool bound, uint32_t offset)
{
    llvm::SmallVector<mlir::Type> parameters;
    llvm::SmallVector<mlir::Type> results;
    if (!isVoid(signature->inner))
    {
        if (isAggregate(signature->inner))
        {
            parameters.push_back(pointerType());
        }
        else
        {
            results.push_back(requiredType(signature->inner, offset));
        }
    }
    if (bound)
    {
        parameters.push_back(pointerType());
    }
    for (const TypePtr& argument : signature->arguments)
    {
        parameters.push_back(isAggregate(argument) ? pointerType() : requiredType(argument, offset));
    }
    return builder.getFunctionType(parameters, results);
}

mlir::Value Emitter::functionAddress(func::FuncOp target)
{
    auto constant = func::ConstantOp::create(
        builder, location, target.getFunctionType(), mlir::SymbolRefAttr::get(&context, target.getSymName()));
    return mlir::UnrealizedConversionCastOp::create(builder, location, pointerType(), constant.getResult())
        .getResult(0);
}

mlir::Value Emitter::closureValue(mlir::Value code, mlir::Value environmentAddress)
{
    const mlir::Value result = allocateBytes(Layout{16, 8});
    store(code, at(result, CODE_OFFSET));
    store(environmentAddress, at(result, ENVIRONMENT_OFFSET));
    return result;
}

func::FuncOp Emitter::closureFunction(const tp::Node& node, const TypePtr& signature, bool thin)
{
    const std::string symbol = mangle(current->name) + (thin ? "__t" : "__c") + std::to_string(node.offset);
    if (auto existing = module.lookupSymbol<func::FuncOp>(symbol))
    {
        return existing;
    }
    const mlir::FunctionType type = signatureType(signature, !thin, node.offset);
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToEnd(module.getBody());
    auto operation = func::FuncOp::create(builder, location, symbol, type);
    operation.setPrivate();
    closures.push_back(ClosureJob{current, &node, operation, signature, environment(node), thin});
    return operation;
}

mlir::Value Emitter::closure(const tp::Node& node)
{
    if (!isClosureReference(node.type) || node.type->inner->variadic || node.children.empty())
    {
        return unsupported(node, "это замыкание пока не поддерживается бэкендом");
    }
    const Environment plan = environment(node);
    const mlir::Value code = functionAddress(closureFunction(node, node.type->inner, false));
    if (plan.captures.empty() && !plan.region)
    {
        return closureValue(code, null());
    }
    if (plan.direct)
    {
        const mlir::Value holder = slot(plan.captures.front().local, node.offset);
        return closureValue(code, load(pointerType(), holder));
    }
    const bool varying =
        std::any_of(plan.captures.begin(), plan.captures.end(), [](const Capture& capture) { return capture.copied; });
    mlir::Value storage;
    if (node.copiesCaptures && !regions.empty())
    {
        storage = regionBytes(regions.back(), plan.layout, node);
    }
    else if (varying && !loops.empty() && !transient.contains(&node))
    {
        storage = regionBytes(frameRegionHandle(), plan.layout, node);
    }
    else
    {
        storage = allocateBytes(plan.layout);
    }
    for (const Capture& capture : plan.captures)
    {
        const TypePtr& type = current->locals[capture.local].type;
        const mlir::Value field = at(storage, capture.offset);
        const mlir::Value source = slot(capture.local, node.offset);
        if (capture.copied)
        {
            storeValue(field, loadValue(source, type, node.offset), type);
        }
        else
        {
            store(source, field);
        }
    }
    if (plan.region)
    {
        store(regions.back(), at(storage, plan.regionOffset));
    }
    return closureValue(code, storage);
}

mlir::Value Emitter::thinClosure(const tp::Node& node, const TypePtr& signature)
{
    if (!node.captures.empty() || needsRegion(node.children.back()))
    {
        return unsupported(node, "замыкание с захватом не превращается в `функ`");
    }
    return functionAddress(closureFunction(node, signature, true));
}

mlir::Value Emitter::functionReference(const tp::Node& node)
{
    const auto found = functions.find(node.text);
    if (found == functions.end() || found->second->external || found->second->builtin || !found->second->foreign.empty()
        || found->second->regionParameter)
    {
        return unsupported(node, "функция `" + node.text + "` как значение пока не поддерживается бэкендом");
    }
    return functionAddress(require(*found->second));
}

func::FuncOp Emitter::adapter(const TypePtr& signature, uint32_t offset)
{
    const std::string key = tp::typeName(signature);
    if (const auto found = adapters.find(key); found != adapters.end())
    {
        return found->second;
    }
    const mlir::FunctionType bound = signatureType(signature, true, offset);
    const mlir::FunctionType thin = signatureType(signature, false, offset);
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToEnd(module.getBody());
    auto operation = func::FuncOp::create(builder, location, "splav_adapter_" + std::to_string(adapters.size()), bound);
    operation.setPrivate();
    adapters.emplace(key, operation);
    mlir::Block* entry = operation.addEntryBlock();
    builder.setInsertionPointToStart(entry);
    const bool indirect = !isVoid(signature->inner) && isAggregate(signature->inner);
    const unsigned environmentIndex = indirect ? 1 : 0;
    llvm::SmallVector<mlir::Value> operands{entry->getArgument(environmentIndex)};
    for (unsigned index = 0; index < entry->getNumArguments(); ++index)
    {
        if (index != environmentIndex)
        {
            operands.push_back(entry->getArgument(index));
        }
    }
    auto call = llvmir::CallOp::create(builder, location, pointerSignature(thin), operands);
    func::ReturnOp::create(builder, location, call.getResults());
    return operation;
}

llvmir::LLVMFunctionType Emitter::pointerSignature(mlir::FunctionType type)
{
    const mlir::Type result =
        type.getNumResults() == 0 ? mlir::Type(llvmir::LLVMVoidType::get(&context)) : type.getResult(0);
    return llvmir::LLVMFunctionType::get(result, llvm::SmallVector<mlir::Type>(type.getInputs()));
}

mlir::Value Emitter::boundThin(const tp::Node& source, const TypePtr& signature)
{
    const mlir::Value target = required(source);
    if (signature->variadic)
    {
        return unsupported(source, "открытый хвост `...` пока не поддерживается бэкендом");
    }
    return closureValue(functionAddress(adapter(signature, source.offset)), target);
}

std::optional<mlir::Value> Emitter::callValue(const tp::Node& node)
{
    const tp::Node* callee = &node.children.front();
    if (callee->op == tp::Op::Deref && callee->conversion == tp::Conversion::None
        && isClosureReference(callee->children.front().type))
    {
        callee = &callee->children.front();
    }
    const bool bound = isClosureReference(callee->type);
    const TypePtr signature = bound ? callee->type->inner : callee->type;
    if (!signature || signature->kind != TypeKind::Function || signature->variadic
        || signature->arguments.size() + 1 != node.children.size())
    {
        return unsupported(node, "этот вызов значения пока не поддерживается бэкендом");
    }
    const mlir::Value target = required(*callee);
    llvm::SmallVector<mlir::Value> values;
    for (size_t index = 1; index < node.children.size(); ++index)
    {
        values.push_back(required(node.children[index]));
    }
    if (terminated())
    {
        return std::nullopt;
    }
    const mlir::FunctionType type = signatureType(signature, bound, node.offset);
    llvm::SmallVector<mlir::Value> operands;
    operands.push_back(bound ? load(pointerType(), at(target, CODE_OFFSET)) : target);
    mlir::Value result;
    if (!isVoid(signature->inner) && isAggregate(signature->inner))
    {
        result = allocate(signature->inner, node.offset);
        operands.push_back(result);
    }
    if (bound)
    {
        operands.push_back(load(pointerType(), at(target, ENVIRONMENT_OFFSET)));
    }
    operands.append(values.begin(), values.end());
    auto call = llvmir::CallOp::create(builder, location, pointerSignature(type), operands);
    if (signature->inner && signature->inner->kind == TypeKind::Never)
    {
        diverge();
        return std::nullopt;
    }
    if (result)
    {
        return result;
    }
    if (call.getNumResults() == 0)
    {
        return std::nullopt;
    }
    return call.getResult();
}

mlir::Value Emitter::regionBytes(mlir::Value region, Layout shape, const tp::Node& node)
{
    return dialect::RegionAllocateOp::create(builder, location, pointerType(), region, word(1),
        builder.getI64IntegerAttr(static_cast<int64_t>(std::max<uint64_t>(shape.size, 1))),
        builder.getI64IntegerAttr(static_cast<int64_t>(std::max<uint64_t>(shape.align, 1))), placeAttribute(node));
}

mlir::Value Emitter::frameRegionHandle()
{
    if (!frameRegion)
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(frame);
        frameRegion = dialect::RegionCreateOp::create(builder, location, pointerType());
    }
    return frameRegion;
}

void Emitter::releaseFrameRegion(func::FuncOp operation)
{
    if (!frameRegion)
    {
        return;
    }
    mlir::OpBuilder::InsertionGuard guard(builder);
    operation.walk([&](dialect::ReturnOp exit)
    {
        builder.setInsertionPoint(exit);
        dialect::RegionReleaseOp::create(builder, location, frameRegion);
    });
}

void Emitter::emitClosure(const ClosureJob& job)
{
    current = job.owner;
    returnType = job.signature->inner;
    mlir::Block* entry = startFrame(job.operation);
    unsigned next = 0;
    if (!isVoid(returnType) && isAggregate(returnType))
    {
        resultAddress = entry->getArgument(next++);
    }
    if (!job.thin)
    {
        const mlir::Value environmentAddress = entry->getArgument(next++);
        builder.setInsertionPointToEnd(frame);
        if (job.plan.direct)
        {
            const Capture& capture = job.plan.captures.front();
            store(environmentAddress, slot(capture.local, job.node->offset));
        }
        else
        {
            for (const Capture& capture : job.plan.captures)
            {
                const mlir::Value field = at(environmentAddress, capture.offset);
                slots[capture.local] = capture.copied ? field : load(pointerType(), field);
            }
        }
        if (job.plan.region)
        {
            regions.push_back(load(pointerType(), at(environmentAddress, job.plan.regionOffset)));
        }
    }
    builder.setInsertionPointToEnd(frame);
    const tp::Node& node = *job.node;
    for (size_t index = 0; index + 1 < node.children.size() && index < job.signature->arguments.size(); ++index)
    {
        const TypePtr& type = job.signature->arguments[index];
        const mlir::Value argument = entry->getArgument(next++);
        mlir::Value holder = argument;
        if (!isAggregate(type))
        {
            holder = temporary(argument, type, node.offset);
        }
        bind(node.children[index], holder, type);
    }
    block(node.children.back());
    finishFrame(job.operation);
}

}
