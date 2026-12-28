#include "codegen/emitter.hpp"

#include "codegen/emission.hpp"
#include "codegen/mangle.hpp"
#include "dialect/splav_dialect.hpp"
#include "dialect/splav_ops.hpp"

#include <algorithm>

namespace splav::codegen
{

namespace
{

namespace func = mlir::func;
namespace llvmir = mlir::LLVM;

constexpr std::string_view ENTRY_NAME = "вход";
constexpr std::string_view RESULT_TYPE = "ядро.прелюдия.Итог";

}

Emitter::Emitter(mlir::MLIRContext& mlirContext, const tp::Program& checked, const Locator& locator)
    : context(mlirContext), program(checked), locate(locator), builder(&mlirContext), location(builder.getUnknownLoc())
{
    for (const tp::Function& item : program.functions)
    {
        functions[item.name] = &item;
    }
    for (const tp::Constant& item : program.constants)
    {
        constants[item.name] = &item;
    }
}

std::string Emitter::run(const std::string& entryModule, mlir::ModuleOp target)
{
    module = target;
    const std::string entryName = entryModule + "::" + std::string(ENTRY_NAME);
    const auto found = functions.find(entryName);
    if (found == functions.end())
    {
        return "в модуле `" + entryModule + "` нет функции `вход`";
    }
    const tp::Function& item = *found->second;
    current = &item;
    const bool fallible = !isVoid(item.result) && item.result->kind == TypeKind::Named
        && tp::typeName(item.result).starts_with(RESULT_TYPE);
    if (!item.parameters.empty() || (!isVoid(item.result) && !fallible))
    {
        report(item.body.offset, "`вход` с параметрами или результатом пока не поддерживается");
    }
    else
    {
        emitEntryPoint(item, require(item));
    }
    while (!pending.empty() || !closures.empty())
    {
        if (!pending.empty())
        {
            const auto [next, operation] = pending.back();
            pending.pop_back();
            emitFunction(*next, operation);
            continue;
        }
        const ClosureJob job = closures.back();
        closures.pop_back();
        emitClosure(job);
    }
    fillTables(startCall);
    return {};
}

std::vector<Failure> Emitter::takeFailures()
{
    return std::move(failures);
}

void Emitter::report(uint32_t offset, const std::string& message)
{
    const std::string moduleName = current != nullptr ? current->module : std::string();
    const bool repeated = std::any_of(failures.begin(), failures.end(), [&](const Failure& failure)
    { return failure.module == moduleName && failure.offset == offset && failure.message == message; });
    if (!repeated)
    {
        failures.push_back(Failure{moduleName, offset, message});
    }
}

mlir::Value Emitter::unsupported(const tp::Node& node, const std::string& message)
{
    report(node.offset, message);
    if (isAggregate(node.type))
    {
        return allocateBytes(Layout{std::max<uint64_t>(layout(node.type).size, 1), 16});
    }
    mlir::Type type = scalarType(node.type);
    if (!type || llvm::isa<llvmir::LLVMPointerType>(type))
    {
        return type ? null() : integer(builder.getI32Type(), 0);
    }
    if (llvm::isa<mlir::FloatType>(type))
    {
        return mlir::arith::ConstantOp::create(builder, location, builder.getFloatAttr(type, 0.0));
    }
    return integer(type, 0);
}

func::FuncOp Emitter::require(const tp::Function& item)
{
    const std::string symbol = mangle(item.name);
    if (auto existing = module.lookupSymbol<func::FuncOp>(symbol))
    {
        return existing;
    }
    const tp::Function* caller = current;
    current = &item;
    llvm::SmallVector<mlir::Type> parameters;
    llvm::SmallVector<mlir::Type> results;
    if (!isVoid(item.result))
    {
        if (isAggregate(item.result))
        {
            parameters.push_back(pointerType());
        }
        else
        {
            results.push_back(requiredType(item.result, item.body.offset));
        }
    }
    if (item.regionParameter)
    {
        parameters.push_back(pointerType());
    }
    for (const uint32_t id : item.parameters)
    {
        const TypePtr& type = item.locals[id].type;
        parameters.push_back(isAggregate(type) ? pointerType() : requiredType(type, item.body.offset));
    }
    current = caller;
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToEnd(module.getBody());
    auto operation = func::FuncOp::create(builder, location, symbol, builder.getFunctionType(parameters, results));
    operation.setPrivate();
    pending.emplace_back(&item, operation);
    return operation;
}

llvmir::LLVMFuncOp Emitter::runtime(llvm::StringRef name, llvm::ArrayRef<mlir::Type> parameters, mlir::Type result)
{
    if (auto existing = module.lookupSymbol<llvmir::LLVMFuncOp>(name))
    {
        return existing;
    }
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToStart(module.getBody());
    const mlir::Type returned = result ? result : llvmir::LLVMVoidType::get(&context);
    return llvmir::LLVMFuncOp::create(builder, location, name, llvmir::LLVMFunctionType::get(returned, parameters));
}

void Emitter::callRuntime(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments)
{
    llvm::SmallVector<mlir::Type> types;
    for (const mlir::Value argument : arguments)
    {
        types.push_back(argument.getType());
    }
    llvmir::CallOp::create(builder, location, runtime(name, types, {}), arguments);
}

mlir::Value Emitter::callRuntime(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments, mlir::Type result)
{
    llvm::SmallVector<mlir::Type> types;
    for (const mlir::Value argument : arguments)
    {
        types.push_back(argument.getType());
    }
    return llvmir::CallOp::create(builder, location, runtime(name, types, result), arguments).getResult();
}

mlir::Value Emitter::text(const std::string& value)
{
    auto [cached, inserted] = texts.try_emplace(value);
    if (inserted)
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(module.getBody());
        const std::string data = value + '\0';
        const auto type = llvmir::LLVMArrayType::get(builder.getI8Type(), data.size());
        cached->second = llvmir::GlobalOp::create(builder, location, type, true, llvmir::Linkage::Internal,
            "splav_text_" + std::to_string(texts.size()), builder.getStringAttr(data));
    }
    return llvmir::AddressOfOp::create(builder, location, cached->second);
}

std::string Emitter::place(const tp::Node& node) const
{
    return locate(current->module, node.offset);
}

mlir::StringAttr Emitter::placeAttribute(const tp::Node& node)
{
    return builder.getStringAttr(place(node));
}

void Emitter::emitEntryPoint(const tp::Function& item, func::FuncOp entry)
{
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToEnd(module.getBody());
    auto main = func::FuncOp::create(builder, location, "main", builder.getFunctionType({}, {builder.getI32Type()}));
    frame = main.addEntryBlock();
    builder.setInsertionPointToStart(frame);
    callRuntime("splav_rt_start", {});
    startCall = &frame->back();
    llvm::SmallVector<mlir::Value> arguments;
    mlir::Value outcome;
    if (!isVoid(item.result))
    {
        outcome = allocate(item.result, item.body.offset);
        builder.setInsertionPointToEnd(frame);
        arguments.push_back(outcome);
    }
    mlir::Value region;
    if (item.regionParameter)
    {
        region = dialect::RegionCreateOp::create(builder, location, pointerType());
        arguments.push_back(region);
    }
    func::CallOp::create(builder, location, entry, arguments);
    if (region)
    {
        dialect::RegionReleaseOp::create(builder, location, region);
    }
    mlir::Value status = integer(builder.getI32Type(), 0);
    if (outcome)
    {
        const mlir::Value tag = load(builder.getI8Type(), outcome);
        status = widened(tag, false, 32);
    }
    func::ReturnOp::create(builder, location, status);
}

void Emitter::emitFunction(const tp::Function& item, func::FuncOp operation)
{
    current = &item;
    returnType = item.result;
    if (item.external || item.builtin || !item.foreign.empty())
    {
        report(item.body.offset, "функция `" + item.name + "` пока не поддерживается бэкендом");
        return;
    }
    mlir::Block* entry = startFrame(operation);
    unsigned next = 0;
    if (!isVoid(item.result) && isAggregate(item.result))
    {
        resultAddress = entry->getArgument(next++);
    }
    if (item.regionParameter)
    {
        regions.push_back(entry->getArgument(next++));
    }
    for (const uint32_t id : item.parameters)
    {
        const mlir::Value argument = entry->getArgument(next++);
        if (isAggregate(item.locals[id].type))
        {
            slots[id] = argument;
            continue;
        }
        const mlir::Value destination = slot(id, item.body.offset);
        builder.setInsertionPointToEnd(frame);
        store(argument, destination);
    }
    builder.setInsertionPointToEnd(frame);
    block(item.body);
    finishFrame(operation);
}

mlir::Block* Emitter::startFrame(func::FuncOp operation)
{
    loops.clear();
    regions.clear();
    regionCleanups.clear();
    transient.clear();
    resultAddress = {};
    frameRegion = {};
    slots.assign(current->locals.size(), mlir::Value());
    frame = operation.addEntryBlock();
    operation.setPublic();
    builder.setInsertionPointToStart(frame);
    return frame;
}

void Emitter::finishFrame(func::FuncOp operation)
{
    if (!terminated())
    {
        if (isVoid(returnType) || resultAddress)
        {
            dialect::ReturnOp::create(builder, location, mlir::ValueRange());
        }
        else
        {
            llvmir::UnreachableOp::create(builder, location);
        }
    }
    releaseFrameRegion(operation);
}

Emitted emit(
    mlir::MLIRContext& context, const tp::Program& program, const std::string& entryModule, const Locator& locate)
{
    Emitted result;
    mlir::OpBuilder builder(&context);
    result.module = mlir::ModuleOp::create(builder.getUnknownLoc());
    Emitter emitter(context, program, locate);
    result.error = emitter.run(entryModule, *result.module);
    result.failures = emitter.takeFailures();
    return result;
}

}
