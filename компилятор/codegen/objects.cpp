#include "codegen/emission.hpp"

#include <algorithm>

namespace splav::codegen
{

namespace
{

namespace func = mlir::func;
namespace llvmir = mlir::LLVM;

constexpr uint64_t DATA_OFFSET = 0;
constexpr uint64_t TABLE_OFFSET = 8;
constexpr uint64_t SLOT_BYTES = 8;

}

bool Emitter::isUnique(const TypePtr& type)
{
    return type && type->kind == TypeKind::Named && type->decl != nullptr && type->decl->key == "Уник"
        && !type->arguments.empty();
}

bool Emitter::isDynamic(const TypePtr& type)
{
    return type && type->kind == TypeKind::Named && type->builtin == "дин";
}

TypePtr Emitter::erasedType(TypePtr type)
{
    while (type && (type->kind == TypeKind::Reference || isUnique(type)))
    {
        type = type->kind == TypeKind::Reference ? type->inner : type->arguments.front();
    }
    return isDynamic(type) ? type : TypePtr();
}

mlir::Value Emitter::heapValue(mlir::Value value, const TypePtr& type, const tp::Node& node)
{
    const Layout shape = layout(type);
    const mlir::Value data = callRuntime("splav_rt_unique_new",
        {word(std::max<uint64_t>(shape.size, 1)), word(std::max<uint64_t>(shape.align, 1)), text(place(node))},
        pointerType());
    if (!isVoid(type))
    {
        storeValue(data, value, type);
    }
    return data;
}

mlir::Value Emitter::box(const tp::Node& node)
{
    const tp::Node& argument = node.children.front();
    const TypePtr held = node.type->arguments.front();
    const mlir::Value value = required(argument);
    if (terminated())
    {
        return allocate(node.type, node.offset);
    }
    const mlir::Value result = allocate(node.type, node.offset);
    if (!isDynamic(held))
    {
        store(heapValue(value, held, node), result);
        return result;
    }
    TypePtr concrete = argument.type;
    while (concrete && concrete->kind == TypeKind::Reference)
    {
        concrete = concrete->inner;
    }
    store(heapValue(value, concrete, node), at(result, DATA_OFFSET));
    store(tableAddress(held, concrete, node.offset), at(result, TABLE_OFFSET));
    return result;
}

void Emitter::unbox(const tp::Node& node)
{
    const mlir::Value held = required(node.children.front());
    if (!terminated())
    {
        callRuntime("splav_rt_unique_free", {load(pointerType(), held)});
    }
}

mlir::Value Emitter::erase(const tp::Node& node)
{
    const tp::Node& source = node.children.front();
    const TypePtr dynamic = erasedType(node.type);
    if (!dynamic || !source.type || source.type->kind != TypeKind::Reference
        || source.type->inner->kind == TypeKind::Reference)
    {
        return unsupported(node, "преобразование в `дин` пока не поддерживается бэкендом");
    }
    TypePtr concrete = source.type->inner;
    mlir::Value data = required(source);
    if (isUnique(concrete) && isDynamic(erasedType(concrete)))
    {
        return loadValue(data, node.type, node.offset);
    }
    while (isUnique(concrete))
    {
        concrete = concrete->arguments.front();
        data = load(pointerType(), data);
    }
    const mlir::Value result = allocate(node.type, node.offset);
    store(data, at(result, DATA_OFFSET));
    store(tableAddress(dynamic, concrete, node.offset), at(result, TABLE_OFFSET));
    return result;
}

mlir::Value Emitter::tableAddress(const TypePtr& dynamic, const TypePtr& concrete, uint32_t offset)
{
    const std::string trait = tp::typeName(dynamic);
    const std::string type = tp::typeName(concrete);
    const auto found = std::find_if(program.tables.begin(), program.tables.end(),
        [&](const tp::MethodTable& table) { return table.trait == trait && table.type == type; });
    if (found == program.tables.end())
    {
        report(offset, "таблица методов `" + trait + "` для `" + type + "` пока не поддерживается бэкендом");
        return null();
    }
    const size_t index = static_cast<size_t>(found - program.tables.begin());
    auto [cached, inserted] = tables.try_emplace(index);
    if (inserted)
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(module.getBody());
        const auto storage = llvmir::LLVMArrayType::get(pointerType(), std::max<uint64_t>(found->methods.size(), 1));
        cached->second = llvmir::GlobalOp::create(builder, location, storage, false, llvmir::Linkage::Internal,
            "splav_table_" + std::to_string(index), mlir::Attribute());
        mlir::Block* initializer = &cached->second.getInitializerRegion().emplaceBlock();
        builder.setInsertionPointToStart(initializer);
        const mlir::Value empty = llvmir::ZeroOp::create(builder, location, storage);
        llvmir::ReturnOp::create(builder, location, mlir::ValueRange{empty});
        for (const std::string& name : found->methods)
        {
            const auto method = functions.find(name);
            if (method == functions.end())
            {
                continue;
            }
            if (method->second->regionParameter || method->second->external || method->second->builtin)
            {
                report(offset, "метод `" + name + "` через `дин` пока не поддерживается бэкендом");
                continue;
            }
            require(*method->second);
        }
    }
    return llvmir::AddressOfOp::create(builder, location, cached->second);
}

void Emitter::fillTables(mlir::Operation* after)
{
    if (after == nullptr)
    {
        return;
    }
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointAfter(after);
    for (const auto& [index, global] : tables)
    {
        const mlir::Value storage = llvmir::AddressOfOp::create(builder, location, global);
        const std::vector<std::string>& methods = program.tables[index].methods;
        for (size_t slot = 0; slot < methods.size(); ++slot)
        {
            const auto method = functions.find(methods[slot]);
            if (method == functions.end() || method->second->external || method->second->builtin)
            {
                continue;
            }
            store(functionAddress(require(*method->second)), at(storage, slot * SLOT_BYTES));
        }
    }
}

std::optional<mlir::Value> Emitter::callDynamic(const tp::Node& node)
{
    const tp::Node& receiver = node.children.front();
    const TypePtr dynamic = erasedType(receiver.type);
    const std::string trait = dynamic ? tp::typeName(dynamic) : std::string();
    const auto entryFound = std::find_if(
        program.traits.begin(), program.traits.end(), [&](const tp::TraitEntry& item) { return item.name == trait; });
    if (!dynamic || entryFound == program.traits.end())
    {
        return unsupported(node, "этот вызов через `дин` пока не поддерживается бэкендом");
    }
    const auto method = std::find(entryFound->methods.begin(), entryFound->methods.end(), node.text);
    if (method == entryFound->methods.end())
    {
        return unsupported(node, "метод `" + node.text + "` через `дин` пока не поддерживается бэкендом");
    }
    const uint64_t slot = static_cast<uint64_t>(method - entryFound->methods.begin());
    const bool direct = receiver.type->kind == TypeKind::Reference && isDynamic(receiver.type->inner);
    const mlir::Value fat =
        direct || receiver.type->kind == TypeKind::Reference ? required(receiver) : address(receiver);
    llvm::SmallVector<mlir::Value> values;
    for (size_t index = 1; index < node.children.size(); ++index)
    {
        values.push_back(required(node.children[index]));
    }
    if (terminated())
    {
        return std::nullopt;
    }
    const mlir::Value data = load(pointerType(), at(fat, DATA_OFFSET));
    const mlir::Value table = load(pointerType(), at(fat, TABLE_OFFSET));
    llvm::SmallVector<mlir::Value> operands{load(pointerType(), at(table, slot * SLOT_BYTES))};
    mlir::Value result;
    mlir::Type returned = llvmir::LLVMVoidType::get(&context);
    if (!isVoid(node.type))
    {
        if (isAggregate(node.type))
        {
            result = allocate(node.type, node.offset);
            operands.push_back(result);
        }
        else
        {
            returned = requiredType(node.type, node.offset);
        }
    }
    operands.push_back(data);
    operands.append(values.begin(), values.end());
    llvm::SmallVector<mlir::Type> parameters;
    for (size_t index = 1; index < operands.size(); ++index)
    {
        parameters.push_back(operands[index].getType());
    }
    auto call =
        llvmir::CallOp::create(builder, location, llvmir::LLVMFunctionType::get(returned, parameters), operands);
    if (node.type && node.type->kind == TypeKind::Never)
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

}
