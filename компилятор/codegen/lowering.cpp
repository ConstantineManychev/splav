#include "codegen/lowering.hpp"

#include "dialect/splav_dialect.hpp"
#include "dialect/splav_ops.hpp"

#include "mlir/Conversion/ArithToLLVM/ArithToLLVM.h"
#include "mlir/Conversion/ControlFlowToLLVM/ControlFlowToLLVM.h"
#include "mlir/Conversion/FuncToLLVM/ConvertFuncToLLVMPass.h"
#include "mlir/Conversion/ReconcileUnrealizedCasts/ReconcileUnrealizedCasts.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/IR/Builders.h"

#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassManager.h"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace splav::codegen
{

namespace
{

namespace arith = mlir::arith;
namespace cf = mlir::cf;
namespace func = mlir::func;
namespace llvmir = mlir::LLVM;

class Lowering
{
public:
    explicit Lowering(mlir::ModuleOp operation)
        : module(operation), context(operation.getContext()), builder(context), location(builder.getUnknownLoc())
    {
    }

    void run()
    {
        std::vector<func::FuncOp> functions;
        module.walk([&](func::FuncOp function) { functions.push_back(function); });
        for (func::FuncOp function : functions)
        {
            lower(blocksOf(function.getBody()), Targets{});
            eraseUnreachable(function.getBody());
        }
    }

private:
    struct Loop
    {
        mlir::Block* step;
        mlir::Block* exit;
    };

    struct Targets
    {
        mlir::Block* yield = nullptr;
        mlir::Block* body = nullptr;
        mlir::Block* exit = nullptr;
        std::vector<Loop> loops;
    };

    static void eraseUnreachable(mlir::Region& region)
    {
        if (region.empty())
        {
            return;
        }
        std::set<mlir::Block*> reached;
        std::vector<mlir::Block*> pending{&region.front()};
        while (!pending.empty())
        {
            mlir::Block* block = pending.back();
            pending.pop_back();
            if (reached.insert(block).second)
            {
                pending.insert(pending.end(), block->succ_begin(), block->succ_end());
            }
        }
        std::vector<mlir::Block*> dead;
        for (mlir::Block* block : blocksOf(region))
        {
            if (!reached.contains(block))
            {
                block->dropAllReferences();
                dead.push_back(block);
            }
        }
        for (mlir::Block* block : dead)
        {
            block->dropAllDefinedValueUses();
            block->erase();
        }
    }

    static std::vector<mlir::Block*> blocksOf(mlir::Region& region)
    {
        std::vector<mlir::Block*> blocks;
        for (mlir::Block& block : region)
        {
            blocks.push_back(&block);
        }
        return blocks;
    }

    void lower(const std::vector<mlir::Block*>& blocks, const Targets& targets)
    {
        for (mlir::Block* block : blocks)
        {
            while (block != nullptr)
            {
                block = lowerBlock(block, targets);
            }
        }
    }

    mlir::Block* lowerBlock(mlir::Block* block, const Targets& targets)
    {
        for (mlir::Operation& operation : llvm::make_early_inc_range(*block))
        {
            if (auto branch = llvm::dyn_cast<dialect::IfOp>(operation))
            {
                return lowerIf(branch, targets);
            }
            if (auto loop = llvm::dyn_cast<dialect::LoopOp>(operation))
            {
                return lowerLoop(loop, targets);
            }
            if (llvm::isa_and_nonnull<dialect::SplavDialect>(operation.getDialect()))
            {
                builder.setInsertionPoint(&operation);
                if (mlir::Block* rest = lowerOperation(operation, targets))
                {
                    return rest;
                }
            }
        }
        return nullptr;
    }

    mlir::Block* lowerOperation(mlir::Operation& operation, const Targets& targets)
    {
        if (llvm::isa<dialect::YieldOp>(operation))
        {
            jump(operation, targets.yield);
        }
        else if (auto condition = llvm::dyn_cast<dialect::ConditionOp>(operation))
        {
            cf::CondBranchOp::create(builder, location, condition.getValue(), targets.body, targets.exit);
            operation.erase();
        }
        else if (auto exit = llvm::dyn_cast<dialect::BreakOp>(operation))
        {
            jump(operation, targets.loops[targets.loops.size() - 1 - exit.getDepth()].exit);
        }
        else if (auto next = llvm::dyn_cast<dialect::ContinueOp>(operation))
        {
            jump(operation, targets.loops[targets.loops.size() - 1 - next.getDepth()].step);
        }
        else if (auto result = llvm::dyn_cast<dialect::ReturnOp>(operation))
        {
            func::ReturnOp::create(builder, location, result.getValues());
            operation.erase();
        }
        else if (auto add = llvm::dyn_cast<dialect::AddOp>(operation))
        {
            return overflowing<llvmir::SAddWithOverflowOp, llvmir::UAddWithOverflowOp>(add, "+");
        }
        else if (auto sub = llvm::dyn_cast<dialect::SubOp>(operation))
        {
            return overflowing<llvmir::SSubWithOverflowOp, llvmir::USubWithOverflowOp>(sub, "-");
        }
        else if (auto mul = llvm::dyn_cast<dialect::MulOp>(operation))
        {
            return overflowing<llvmir::SMulWithOverflowOp, llvmir::UMulWithOverflowOp>(mul, "*");
        }
        else if (auto divide = llvm::dyn_cast<dialect::DivOp>(operation))
        {
            return division(divide);
        }
        else if (auto remainder = llvm::dyn_cast<dialect::RemOp>(operation))
        {
            return modulo(remainder);
        }
        else if (auto left = llvm::dyn_cast<dialect::ShiftLeftOp>(operation))
        {
            return shift(left, [&](mlir::Value value, mlir::Value amount) -> mlir::Value
            { return arith::ShLIOp::create(builder, location, value, amount); });
        }
        else if (auto right = llvm::dyn_cast<dialect::ShiftRightOp>(operation))
        {
            const bool arithmetic = right.getIsSigned();
            return shift(right, [&](mlir::Value value, mlir::Value amount) -> mlir::Value
            {
                if (arithmetic)
                {
                    return arith::ShRSIOp::create(builder, location, value, amount);
                }
                return arith::ShRUIOp::create(builder, location, value, amount);
            });
        }
        else if (auto negate = llvm::dyn_cast<dialect::NegateOp>(operation))
        {
            return negation(negate);
        }
        else if (auto cast = llvm::dyn_cast<dialect::CastOp>(operation))
        {
            return conversion(cast);
        }
        else if (auto character = llvm::dyn_cast<dialect::CharCastOp>(operation))
        {
            return characterCast(character);
        }
        else if (auto truncated = llvm::dyn_cast<dialect::FloatToIntOp>(operation))
        {
            return floatToInteger(truncated);
        }
        else if (auto field = llvm::dyn_cast<dialect::FieldAddressOp>(operation))
        {
            replace(operation, bytesAfter(field.getBase(), constant(builder.getI64Type(), field.getOffset())));
        }
        else if (auto element = llvm::dyn_cast<dialect::ElementAddressOp>(operation))
        {
            return elementAddress(element);
        }
        else if (auto bounds = llvm::dyn_cast<dialect::SliceBoundsOp>(operation))
        {
            return sliceBounds(bounds);
        }
        else if (auto created = llvm::dyn_cast<dialect::RegionCreateOp>(operation))
        {
            replace(operation, callRuntime("splav_rt_region_create", {}, pointer()));
        }
        else if (auto released = llvm::dyn_cast<dialect::RegionReleaseOp>(operation))
        {
            panic("splav_rt_region_release", {released.getRegion()});
            operation.erase();
        }
        else if (auto allocated = llvm::dyn_cast<dialect::RegionAllocateOp>(operation))
        {
            const mlir::Value stride = constant(builder.getI64Type(), allocated.getStride());
            const mlir::Value alignment = constant(builder.getI64Type(), allocated.getAlignment());
            replace(operation,
                callRuntime("splav_rt_region_allocate",
                    {allocated.getRegion(), allocated.getCount(), stride, alignment, text(allocated.getPlace())},
                    pointer()));
        }
        return nullptr;
    }

    mlir::Type pointer()
    {
        return llvmir::LLVMPointerType::get(context);
    }

    void replace(mlir::Operation& operation, mlir::Value value)
    {
        operation.getResult(0).replaceAllUsesWith(value);
        operation.erase();
    }

    mlir::Value bytesAfter(mlir::Value base, mlir::Value bytes)
    {
        return llvmir::GEPOp::create(
            builder, location, pointer(), builder.getI8Type(), base, llvm::ArrayRef<llvmir::GEPArg>{bytes});
    }

    mlir::Value callRuntime(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments, mlir::Type result)
    {
        auto target = module.lookupSymbol<llvmir::LLVMFuncOp>(name);
        if (!target)
        {
            llvm::SmallVector<mlir::Type> types;
            for (const mlir::Value argument : arguments)
            {
                types.push_back(argument.getType());
            }
            mlir::OpBuilder::InsertionGuard guard(builder);
            builder.setInsertionPointToStart(module.getBody());
            target = llvmir::LLVMFuncOp::create(builder, location, name, llvmir::LLVMFunctionType::get(result, types));
        }
        return llvmir::CallOp::create(builder, location, target, arguments).getResult();
    }

    mlir::Block* elementAddress(dialect::ElementAddressOp operation)
    {
        const mlir::Value index = operation.getIndex();
        const mlir::Value length = operation.getLength();
        const std::string place = operation.getPlace().str();
        const mlir::Value outside = compare(arith::CmpIPredicate::uge, index, length);
        guard(outside, [&] { panic("splav_rt_panic_index", {index, length, text(place)}); });
        builder.setInsertionPoint(operation);
        const mlir::Value stride = constant(builder.getI64Type(), operation.getStride());
        const mlir::Value bytes = arith::MulIOp::create(builder, location, index, stride);
        mlir::Block* rest = operation->getBlock();
        replace(*operation.getOperation(), bytesAfter(operation.getBase(), bytes));
        return rest;
    }

    mlir::Block* sliceBounds(dialect::SliceBoundsOp operation)
    {
        const mlir::Value from = operation.getFrom();
        const mlir::Value to = operation.getTo();
        const mlir::Value length = operation.getLength();
        const std::string place = operation.getPlace().str();
        const mlir::Value reversed = compare(arith::CmpIPredicate::ugt, from, to);
        const mlir::Value beyond = compare(arith::CmpIPredicate::ugt, to, length);
        const mlir::Value outside = arith::OrIOp::create(builder, location, reversed, beyond);
        mlir::Block* rest = guard(outside, [&] { panic("splav_rt_panic_bounds", {from, to, length, text(place)}); });
        operation.erase();
        return rest;
    }

    mlir::Value realConstant(double value)
    {
        return arith::ConstantOp::create(builder, location, builder.getF64FloatAttr(value));
    }

    mlir::Block* floatToInteger(dialect::FloatToIntOp operation)
    {
        const mlir::Value value = operation.getValue();
        const bool targetSigned = operation.getTargetSigned();
        const bool single = operation.getSingle();
        const std::string type = operation.getTypeName().str();
        const std::string place = operation.getPlace().str();
        const mlir::Type target = operation.getResult().getType();
        const unsigned bits = target.getIntOrFloatBitWidth();
        const mlir::Value truncated = llvmir::FTruncOp::create(builder, location, value);
        const mlir::Value size = llvmir::FAbsOp::create(builder, location, truncated);
        const mlir::Value finite = arith::CmpFOp::create(
            builder, location, arith::CmpFPredicate::OLT, size, realConstant(18446744073709551616.0));
        const mlir::Value broken = arith::XOrIOp::create(builder, location, finite, constant(builder.getI1Type(), 1));
        guard(broken, [&] { panic("splav_rt_panic_float_range", {value, word(single), text(type), text(place)}); });
        builder.setInsertionPoint(operation);
        const mlir::Value magnitude = arith::FPToUIOp::create(builder, location, builder.getI64Type(), size);
        const mlir::Value below =
            arith::CmpFOp::create(builder, location, arith::CmpFPredicate::OLT, truncated, realConstant(0.0));
        const mlir::Value nonzero = compare(arith::CmpIPredicate::ne, magnitude, constant(builder.getI64Type(), 0));
        const mlir::Value negative = arith::AndIOp::create(builder, location, below, nonzero);
        const uint64_t half = uint64_t{1} << (bits - 1);
        const uint64_t largest = targetSigned ? half - 1 : bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
        const uint64_t lowest = targetSigned ? half : 0;
        const mlir::Value limit = arith::SelectOp::create(builder, location, negative,
            constant(builder.getI64Type(), lowest), constant(builder.getI64Type(), largest));
        const mlir::Value failed = compare(arith::CmpIPredicate::ugt, magnitude, limit);
        guard(failed, [&]
        {
            const mlir::Value flag = arith::ExtUIOp::create(builder, location, builder.getI32Type(), negative);
            panic("splav_rt_panic_cast_magnitude", {magnitude, flag, text(type), text(place)});
        });
        builder.setInsertionPoint(operation);
        const mlir::Value mirrored =
            arith::SubIOp::create(builder, location, constant(builder.getI64Type(), 0), magnitude);
        mlir::Value result = arith::SelectOp::create(builder, location, negative, mirrored, magnitude);
        if (bits < 64)
        {
            result = arith::TruncIOp::create(builder, location, target, result);
        }
        mlir::Block* rest = operation->getBlock();
        replace(*operation.getOperation(), result);
        return rest;
    }

    void jump(mlir::Operation& operation, mlir::Block* target)
    {
        cf::BranchOp::create(builder, location, target);
        operation.erase();
    }

    std::vector<mlir::Block*> moveBefore(mlir::Region& region, mlir::Block* position)
    {
        std::vector<mlir::Block*> blocks = blocksOf(region);
        mlir::Region* target = position->getParent();
        target->getBlocks().splice(position->getIterator(), region.getBlocks());
        return blocks;
    }

    mlir::Block* lowerIf(dialect::IfOp operation, const Targets& targets)
    {
        mlir::Block* head = operation->getBlock();
        mlir::Block* after = head->splitBlock(operation.getOperation());
        const std::vector<mlir::Block*> then = moveBefore(operation.getThenRegion(), after);
        const std::vector<mlir::Block*> otherwise = moveBefore(operation.getElseRegion(), after);
        builder.setInsertionPointToEnd(head);
        cf::CondBranchOp::create(builder, location, operation.getCondition(), then.front(), otherwise.front());
        operation.erase();
        Targets inner = targets;
        inner.yield = after;
        lower(then, inner);
        lower(otherwise, inner);
        return after;
    }

    mlir::Block* lowerLoop(dialect::LoopOp operation, const Targets& targets)
    {
        mlir::Block* head = operation->getBlock();
        mlir::Block* after = head->splitBlock(operation.getOperation());
        const std::vector<mlir::Block*> condition = moveBefore(operation.getCondition(), after);
        const std::vector<mlir::Block*> body = moveBefore(operation.getBody(), after);
        const std::vector<mlir::Block*> step = moveBefore(operation.getStep(), after);
        builder.setInsertionPointToEnd(head);
        cf::BranchOp::create(builder, location, condition.front());
        operation.erase();
        Targets test = targets;
        test.yield = nullptr;
        test.body = body.front();
        test.exit = after;
        lower(condition, test);
        Targets inner = targets;
        inner.yield = step.front();
        inner.loops.push_back(Loop{step.front(), after});
        lower(body, inner);
        Targets last = targets;
        last.yield = condition.front();
        lower(step, last);
        return after;
    }

    mlir::Value constant(mlir::Type type, uint64_t bits)
    {
        const llvm::APInt value(64, bits);
        return arith::ConstantOp::create(
            builder, location, builder.getIntegerAttr(type, value.zextOrTrunc(type.getIntOrFloatBitWidth())));
    }

    mlir::Value compare(arith::CmpIPredicate predicate, mlir::Value left, mlir::Value right)
    {
        return arith::CmpIOp::create(builder, location, predicate, left, right);
    }

    mlir::Value extended(mlir::Value value, bool isSigned)
    {
        if (value.getType().getIntOrFloatBitWidth() >= 64)
        {
            return value;
        }
        const mlir::Type wide = builder.getI64Type();
        if (isSigned)
        {
            return arith::ExtSIOp::create(builder, location, wide, value);
        }
        return arith::ExtUIOp::create(builder, location, wide, value);
    }

    mlir::Value text(llvm::StringRef value)
    {
        auto [entry, inserted] = texts.try_emplace(value.str());
        if (inserted)
        {
            mlir::OpBuilder::InsertionGuard guard(builder);
            builder.setInsertionPointToStart(module.getBody());
            const std::string data = value.str() + '\0';
            const auto type = llvmir::LLVMArrayType::get(builder.getI8Type(), data.size());
            entry->second = llvmir::GlobalOp::create(builder, location, type, true, llvmir::Linkage::Internal,
                "splav_place_" + std::to_string(texts.size()), builder.getStringAttr(data));
        }
        return llvmir::AddressOfOp::create(builder, location, entry->second);
    }

    llvmir::LLVMFuncOp runtime(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments)
    {
        if (auto existing = module.lookupSymbol<llvmir::LLVMFuncOp>(name))
        {
            return existing;
        }
        llvm::SmallVector<mlir::Type> types;
        for (const mlir::Value argument : arguments)
        {
            types.push_back(argument.getType());
        }
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(module.getBody());
        const auto signature = llvmir::LLVMFunctionType::get(llvmir::LLVMVoidType::get(context), types);
        return llvmir::LLVMFuncOp::create(builder, location, name, signature);
    }

    template <typename Fill>
    mlir::Block* guard(mlir::Value failed, const Fill& fill)
    {
        mlir::Block* head = builder.getInsertionBlock();
        mlir::Block* rest = head->splitBlock(builder.getInsertionPoint());
        mlir::Block* trap = new mlir::Block();
        head->getParent()->getBlocks().insert(rest->getIterator(), trap);
        builder.setInsertionPointToEnd(head);
        cf::CondBranchOp::create(builder, location, failed, trap, rest);
        builder.setInsertionPointToStart(trap);
        fill();
        llvmir::UnreachableOp::create(builder, location);
        builder.setInsertionPointToStart(rest);
        return rest;
    }

    void panic(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments)
    {
        llvmir::CallOp::create(builder, location, runtime(name, arguments), arguments);
    }

    template <typename Signed, typename Unsigned, typename Operation>
    mlir::Block* overflowing(Operation operation, llvm::StringRef symbol)
    {
        const mlir::Value left = operation.getLeft();
        const mlir::Value right = operation.getRight();
        const bool isSigned = operation.getIsSigned();
        const auto pair = llvmir::LLVMStructType::getLiteral(context, {left.getType(), builder.getI1Type()});
        const mlir::Value checked = isSigned ? Signed::create(builder, location, pair, left, right).getResult()
                                             : Unsigned::create(builder, location, pair, left, right).getResult();
        const mlir::Value value = llvmir::ExtractValueOp::create(builder, location, checked, 0);
        const mlir::Value overflow = llvmir::ExtractValueOp::create(builder, location, checked, 1);
        operation.getResult().replaceAllUsesWith(value);
        const std::string type = operation.getTypeName().str();
        const std::string place = operation.getPlace().str();
        mlir::Block* rest = guard(overflow, [&]
        {
            panic("splav_rt_panic_overflow",
                {extended(left, isSigned), extended(right, isSigned), word(isSigned), text(symbol), text(type),
                    text(place)});
        });
        operation.erase();
        return rest;
    }

    mlir::Value word(bool value)
    {
        return constant(builder.getI32Type(), value ? 1 : 0);
    }

    template <typename Operation>
    mlir::Block* dividing(Operation operation, llvm::StringRef symbol, bool quotient)
    {
        const mlir::Value left = operation.getLeft();
        const mlir::Value right = operation.getRight();
        const bool isSigned = operation.getIsSigned();
        const std::string type = operation.getTypeName().str();
        const std::string place = operation.getPlace().str();
        const mlir::Type width = left.getType();
        const mlir::Value zero = compare(arith::CmpIPredicate::eq, right, constant(width, 0));
        guard(zero, [&] { panic("splav_rt_panic_zero", {text(place)}); });
        builder.setInsertionPoint(operation);
        mlir::Value divisor = right;
        if (isSigned)
        {
            const mlir::Value minusOne = compare(arith::CmpIPredicate::eq, right, constant(width, ~uint64_t{0}));
            if (quotient)
            {
                const uint64_t lowest = uint64_t{1} << (width.getIntOrFloatBitWidth() - 1);
                const mlir::Value minimum = compare(arith::CmpIPredicate::eq, left, constant(width, lowest));
                const mlir::Value overflow = arith::AndIOp::create(builder, location, minusOne, minimum);
                guard(overflow, [&]
                {
                    panic("splav_rt_panic_overflow",
                        {extended(left, true), extended(right, true), word(true), text(symbol), text(type),
                            text(place)});
                });
                builder.setInsertionPoint(operation);
            }
            else
            {
                divisor = arith::SelectOp::create(builder, location, minusOne, constant(width, 1), right);
            }
        }
        mlir::Value value;
        if (quotient)
        {
            value = isSigned ? arith::DivSIOp::create(builder, location, left, divisor).getResult()
                             : arith::DivUIOp::create(builder, location, left, divisor).getResult();
        }
        else
        {
            value = isSigned ? arith::RemSIOp::create(builder, location, left, divisor).getResult()
                             : arith::RemUIOp::create(builder, location, left, divisor).getResult();
        }
        mlir::Block* rest = operation->getBlock();
        operation.getResult().replaceAllUsesWith(value);
        operation.erase();
        return rest;
    }

    mlir::Block* division(dialect::DivOp operation)
    {
        return dividing(operation, "/", true);
    }

    mlir::Block* modulo(dialect::RemOp operation)
    {
        return dividing(operation, "%", false);
    }

    template <typename Operation, typename Shift>
    mlir::Block* shift(Operation operation, const Shift& apply)
    {
        const mlir::Value value = operation.getValue();
        const mlir::Value amount = operation.getAmount();
        const bool amountSigned = operation.getAmountSigned();
        const std::string type = operation.getTypeName().str();
        const std::string place = operation.getPlace().str();
        const mlir::Type width = value.getType();
        const mlir::Value wide = extended(amount, amountSigned);
        const mlir::Value outside =
            compare(arith::CmpIPredicate::uge, wide, constant(builder.getI64Type(), width.getIntOrFloatBitWidth()));
        guard(outside, [&] { panic("splav_rt_panic_shift", {wide, word(amountSigned), text(type), text(place)}); });
        builder.setInsertionPoint(operation);
        mlir::Value narrowed = wide;
        if (width.getIntOrFloatBitWidth() < 64)
        {
            narrowed = arith::TruncIOp::create(builder, location, width, wide);
        }
        const mlir::Value result = apply(value, narrowed);
        mlir::Block* rest = operation->getBlock();
        operation.getResult().replaceAllUsesWith(result);
        operation.erase();
        return rest;
    }

    mlir::Block* negation(dialect::NegateOp operation)
    {
        const mlir::Value value = operation.getValue();
        const bool isSigned = operation.getIsSigned();
        const std::string type = operation.getTypeName().str();
        const std::string place = operation.getPlace().str();
        const mlir::Type width = value.getType();
        const uint64_t forbidden = uint64_t{1} << (width.getIntOrFloatBitWidth() - 1);
        const mlir::Value failed = isSigned ? compare(arith::CmpIPredicate::eq, value, constant(width, forbidden))
                                            : compare(arith::CmpIPredicate::ne, value, constant(width, 0));
        guard(failed, [&]
        { panic("splav_rt_panic_negate", {extended(value, isSigned), word(isSigned), text(type), text(place)}); });
        builder.setInsertionPoint(operation);
        const mlir::Value result = arith::SubIOp::create(builder, location, constant(width, 0), value);
        mlir::Block* rest = operation->getBlock();
        operation.getResult().replaceAllUsesWith(result);
        operation.erase();
        return rest;
    }

    mlir::Value outsideRange(mlir::Value wide, bool sourceSigned, bool targetSigned, unsigned bits)
    {
        const mlir::Type type = builder.getI64Type();
        const uint64_t half = uint64_t{1} << (bits - 1);
        if (targetSigned && sourceSigned)
        {
            const mlir::Value below = compare(arith::CmpIPredicate::slt, wide, constant(type, 0 - half));
            const mlir::Value above = compare(arith::CmpIPredicate::sgt, wide, constant(type, half - 1));
            return arith::OrIOp::create(builder, location, below, above);
        }
        if (targetSigned)
        {
            return compare(arith::CmpIPredicate::ugt, wide, constant(type, half - 1));
        }
        const uint64_t largest = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
        const mlir::Value above = compare(arith::CmpIPredicate::ugt, wide, constant(type, largest));
        if (!sourceSigned)
        {
            return above;
        }
        const mlir::Value negative = compare(arith::CmpIPredicate::slt, wide, constant(type, 0));
        if (bits >= 64)
        {
            return negative;
        }
        return arith::OrIOp::create(builder, location, negative, above);
    }

    mlir::Block* conversion(dialect::CastOp operation)
    {
        const mlir::Value value = operation.getValue();
        const bool sourceSigned = operation.getSourceSigned();
        const bool targetSigned = operation.getTargetSigned();
        const std::string type = operation.getTypeName().str();
        const std::string place = operation.getPlace().str();
        const mlir::Type target = operation.getResult().getType();
        const unsigned bits = target.getIntOrFloatBitWidth();
        const mlir::Value wide = extended(value, sourceSigned);
        const mlir::Value failed = outsideRange(wide, sourceSigned, targetSigned, bits);
        guard(failed, [&] { panic("splav_rt_panic_cast", {wide, word(sourceSigned), text(type), text(place)}); });
        builder.setInsertionPoint(operation);
        mlir::Value result = wide;
        if (bits < 64)
        {
            result = arith::TruncIOp::create(builder, location, target, wide);
        }
        mlir::Block* rest = operation->getBlock();
        operation.getResult().replaceAllUsesWith(result);
        operation.erase();
        return rest;
    }

    mlir::Block* characterCast(dialect::CharCastOp operation)
    {
        const bool sourceSigned = operation.getSourceSigned();
        const std::string place = operation.getPlace().str();
        const mlir::Type type = builder.getI64Type();
        const mlir::Value wide = extended(operation.getValue(), sourceSigned);
        const mlir::Value tooLarge = compare(arith::CmpIPredicate::ugt, wide, constant(type, 0x10FFFF));
        const mlir::Value offset = arith::SubIOp::create(builder, location, wide, constant(type, 0xD800));
        const mlir::Value surrogate = compare(arith::CmpIPredicate::ult, offset, constant(type, 0x800));
        const mlir::Value failed = arith::OrIOp::create(builder, location, tooLarge, surrogate);
        guard(failed, [&] { panic("splav_rt_panic_char", {wide, word(sourceSigned), text(place)}); });
        builder.setInsertionPoint(operation);
        const mlir::Value result = arith::TruncIOp::create(builder, location, builder.getI32Type(), wide);
        mlir::Block* rest = operation->getBlock();
        operation.getResult().replaceAllUsesWith(result);
        operation.erase();
        return rest;
    }

    mlir::ModuleOp module;
    mlir::MLIRContext* context;
    mlir::OpBuilder builder;
    mlir::Location location;
    std::map<std::string, llvmir::GlobalOp> texts;
};

}

bool lowerToLlvm(mlir::ModuleOp module)
{
    Lowering(module).run();
    mlir::PassManager passes(module.getContext());
    passes.addPass(mlir::createConvertControlFlowToLLVMPass());
    passes.addPass(mlir::createArithToLLVMConversionPass());
    passes.addPass(mlir::createConvertFuncToLLVMPass());
    passes.addPass(mlir::createReconcileUnrealizedCastsPass());
    return mlir::succeeded(passes.run(module));
}

}
