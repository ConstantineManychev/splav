#include "codegen/emission.hpp"

#include <algorithm>

namespace splav::codegen
{

namespace
{

namespace arith = mlir::arith;
namespace llvmir = mlir::LLVM;

constexpr uint64_t SLICE_LENGTH_OFFSET = 8;
constexpr unsigned LARGEST_STACK_ALIGNMENT = 4096;

}

mlir::Type Emitter::pointerType()
{
    return llvmir::LLVMPointerType::get(&context);
}

mlir::Value Emitter::integer(mlir::Type type, uint64_t bits)
{
    const llvm::APInt value(64, bits);
    return arith::ConstantOp::create(
        builder, location, builder.getIntegerAttr(type, value.zextOrTrunc(type.getIntOrFloatBitWidth())));
}

mlir::Value Emitter::word(uint64_t value)
{
    return integer(builder.getI64Type(), value);
}

mlir::Value Emitter::truth(bool value)
{
    return integer(builder.getI1Type(), value ? 1 : 0);
}

mlir::Value Emitter::null()
{
    return llvmir::ZeroOp::create(builder, location, pointerType());
}

unsigned Emitter::laneAlignment(mlir::Type type)
{
    const auto lanes = llvm::dyn_cast<mlir::VectorType>(type);
    return lanes ? std::max(lanes.getElementTypeBitWidth() / 8, 1u) : 0;
}

mlir::Value Emitter::allocateBytes(Layout shape)
{
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToStart(frame);
    const mlir::Value one = word(1);
    const auto type = llvmir::LLVMArrayType::get(builder.getI8Type(), std::max<uint64_t>(shape.size, 1));
    const unsigned alignment =
        static_cast<unsigned>(std::min<uint64_t>(std::max<uint64_t>(shape.align, 1), LARGEST_STACK_ALIGNMENT));
    return llvmir::AllocaOp::create(builder, location, pointerType(), type, one, alignment);
}

mlir::Value Emitter::allocateScalar(mlir::Type type)
{
    mlir::OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToStart(frame);
    const mlir::Value one = word(1);
    return llvmir::AllocaOp::create(builder, location, pointerType(), type, one, 0);
}

mlir::Value Emitter::allocate(const TypePtr& type, uint32_t offset)
{
    if (!supported(type))
    {
        report(offset, "тип `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return allocateBytes(Layout{std::max<uint64_t>(layout(type).size, 16), 16});
    }
    if (isAggregate(type))
    {
        return allocateBytes(layout(type));
    }
    return allocateScalar(requiredType(type, offset));
}

mlir::Value Emitter::load(mlir::Type type, mlir::Value address)
{
    return llvmir::LoadOp::create(builder, location, type, address, laneAlignment(type));
}

void Emitter::store(mlir::Value value, mlir::Value address)
{
    llvmir::StoreOp::create(builder, location, value, address, laneAlignment(value.getType()));
}

mlir::Value Emitter::at(mlir::Value base, uint64_t bytes)
{
    return bytes == 0 ? base : at(base, word(bytes));
}

mlir::Value Emitter::at(mlir::Value base, mlir::Value bytes)
{
    return llvmir::GEPOp::create(
        builder, location, pointerType(), builder.getI8Type(), base, llvm::ArrayRef<llvmir::GEPArg>{bytes});
}

void Emitter::copyBytes(mlir::Value destination, mlir::Value source, uint64_t size)
{
    if (size != 0)
    {
        llvmir::MemmoveOp::create(builder, location, destination, source, word(size), false);
    }
}

void Emitter::zeroBytes(mlir::Value destination, uint64_t size)
{
    if (size != 0)
    {
        llvmir::MemsetOp::create(builder, location, destination, integer(builder.getI8Type(), 0), word(size), false);
    }
}

mlir::Value Emitter::loadValue(mlir::Value address, const TypePtr& type, uint32_t offset)
{
    if (isAggregate(type))
    {
        const mlir::Value copy = allocate(type, offset);
        copyBytes(copy, address, layout(type).size);
        return copy;
    }
    return load(requiredType(type, offset), address);
}

void Emitter::storeValue(mlir::Value destination, mlir::Value value, const TypePtr& type)
{
    if (isAggregate(type))
    {
        copyBytes(destination, value, layout(type).size);
        return;
    }
    store(value, destination);
}

mlir::Value Emitter::temporary(mlir::Value value, const TypePtr& type, uint32_t offset)
{
    if (isAggregate(type))
    {
        return value;
    }
    const mlir::Value holder = allocate(type, offset);
    store(value, holder);
    return holder;
}

mlir::Value Emitter::fatPointer(mlir::Value data, mlir::Value length)
{
    const mlir::Value result = allocateBytes(FAT_POINTER);
    store(data, result);
    store(length, at(result, SLICE_LENGTH_OFFSET));
    return result;
}

mlir::Value Emitter::dataOf(mlir::Value fat)
{
    return load(pointerType(), fat);
}

mlir::Value Emitter::lengthOf(mlir::Value fat)
{
    return load(builder.getI64Type(), at(fat, SLICE_LENGTH_OFFSET));
}

mlir::Value Emitter::slot(uint32_t id, uint32_t offset)
{
    if (id >= slots.size())
    {
        report(offset, "локальное имя вне функции пока не поддерживается бэкендом");
        return allocateBytes(Layout{16, 16});
    }
    if (!slots[id])
    {
        slots[id] = allocate(current->locals[id].type, offset);
    }
    return slots[id];
}

bool Emitter::terminated() const
{
    mlir::Block* block = builder.getInsertionBlock();
    return !block->empty() && block->back().hasTrait<mlir::OpTrait::IsTerminator>();
}

void Emitter::diverge()
{
    llvmir::UnreachableOp::create(builder, location);
    builder.createBlock(builder.getInsertionBlock()->getParent());
}

}
