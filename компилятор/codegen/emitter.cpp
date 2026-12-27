#include "codegen/emitter.hpp"

#include "codegen/mangle.hpp"
#include "dialect/splav_dialect.hpp"
#include "dialect/splav_ops.hpp"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/IR/Builders.h"

#include <algorithm>
#include <map>
#include <optional>
#include <string_view>

namespace splav::codegen
{

namespace
{

namespace arith = mlir::arith;
namespace func = mlir::func;
namespace llvmir = mlir::LLVM;

constexpr std::string_view ENTRY_NAME = "вход";
constexpr std::string_view PRINT_OUTPUT = "ядро.консоль::печать";
constexpr std::string_view PRINT_ERROR = "ядро.консоль::ошибка";
constexpr uint32_t STANDARD_OUTPUT = 1;
constexpr uint32_t STANDARD_ERROR = 2;

bool signedBuiltin(std::string_view name)
{
    return name.starts_with("ц") || name == "смещ";
}

unsigned integerWidth(std::string_view name)
{
    if (name == "ц8" || name == "н8")
    {
        return 8;
    }
    if (name == "ц16" || name == "н16")
    {
        return 16;
    }
    if (name == "ц32" || name == "н32")
    {
        return 32;
    }
    if (name == "ц64" || name == "н64" || name == "разм" || name == "смещ")
    {
        return 64;
    }
    return 0;
}

bool isSigned(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    return type->kind == TypeKind::LiteralInteger || (type->kind == TypeKind::Integer && signedBuiltin(type->builtin));
}

std::string scalarName(const TypePtr& type)
{
    return type && type->kind == TypeKind::Integer ? type->builtin : "ц32";
}

class Emitter
{
public:
    Emitter(mlir::MLIRContext& mlirContext, const tp::Program& checked, const Locator& locator)
        : context(mlirContext), program(checked), locate(locator), builder(&mlirContext),
          location(builder.getUnknownLoc())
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

    Emitted run(const std::string& entryModule)
    {
        Emitted result;
        result.module = mlir::ModuleOp::create(location);
        module = *result.module;
        const std::string entry = entryModule + "::" + std::string(ENTRY_NAME);
        const auto found = functions.find(entry);
        if (found == functions.end())
        {
            result.error = "в модуле `" + entryModule + "` нет функции `вход`";
        }
        else
        {
            current = found->second;
            if (!found->second->parameters.empty() || !isVoid(found->second->result))
            {
                report(found->second->body.offset, "`вход` с параметрами или результатом пока не поддерживается");
            }
            else
            {
                emitEntryPoint(require(*found->second));
            }
        }
        while (!pending.empty())
        {
            const auto [item, operation] = pending.back();
            pending.pop_back();
            emitFunction(*item, operation);
        }
        result.failures = std::move(failures);
        return result;
    }

private:
    struct Loop
    {
        std::string label;
    };

    static bool isVoid(const TypePtr& type)
    {
        return !type || type->kind == TypeKind::Void || type->kind == TypeKind::Never;
    }

    void report(uint32_t offset, const std::string& message)
    {
        const std::string moduleName = current != nullptr ? current->module : std::string();
        const bool repeated = std::any_of(failures.begin(), failures.end(), [&](const Failure& failure)
        { return failure.module == moduleName && failure.offset == offset && failure.message == message; });
        if (!repeated)
        {
            failures.push_back(Failure{moduleName, offset, message});
        }
    }

    mlir::Type lowered(const TypePtr& type)
    {
        if (!type)
        {
            return {};
        }
        switch (type->kind)
        {
        case TypeKind::Integer:
        {
            const unsigned width = integerWidth(type->builtin);
            return width != 0 ? builder.getIntegerType(width) : mlir::Type();
        }
        case TypeKind::LiteralInteger:
        case TypeKind::Char:
            return builder.getI32Type();
        case TypeKind::Bool:
            return builder.getI1Type();
        case TypeKind::Reference:
        case TypeKind::Pointer:
            return lowered(type->inner) ? llvmir::LLVMPointerType::get(&context) : mlir::Type();
        default:
            return {};
        }
    }

    mlir::Type required(const TypePtr& type, uint32_t offset)
    {
        if (mlir::Type result = lowered(type))
        {
            return result;
        }
        report(offset, "тип `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return builder.getI32Type();
    }

    mlir::Value integer(mlir::Type type, uint64_t bits)
    {
        const unsigned width = type.getIntOrFloatBitWidth();
        const llvm::APInt value(64, bits);
        return arith::ConstantOp::create(builder, location, builder.getIntegerAttr(type, value.zextOrTrunc(width)));
    }

    mlir::Value truth(bool value)
    {
        return integer(builder.getI1Type(), value ? 1 : 0);
    }

    mlir::Value placeholder(const TypePtr& type)
    {
        mlir::Type result = lowered(type);
        if (!result || llvm::isa<llvmir::LLVMPointerType>(result))
        {
            result = builder.getI32Type();
        }
        return integer(result, 0);
    }

    mlir::Value unsupported(const tp::Node& node, const std::string& message)
    {
        report(node.offset, message);
        return placeholder(node.type);
    }

    mlir::Value allocate(mlir::Type type)
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(frame);
        const mlir::Value one = arith::ConstantOp::create(builder, location, builder.getI64IntegerAttr(1));
        return llvmir::AllocaOp::create(builder, location, llvmir::LLVMPointerType::get(&context), type, one, 0);
    }

    void diverge()
    {
        llvmir::UnreachableOp::create(builder, location);
        builder.createBlock(builder.getInsertionBlock()->getParent());
    }

    mlir::Value load(mlir::Type type, mlir::Value address)
    {
        return llvmir::LoadOp::create(builder, location, type, address);
    }

    void store(mlir::Value value, mlir::Value address)
    {
        llvmir::StoreOp::create(builder, location, value, address);
    }

    bool terminated() const
    {
        mlir::Block* block = builder.getInsertionBlock();
        return !block->empty() && block->back().hasTrait<mlir::OpTrait::IsTerminator>();
    }

    func::FuncOp require(const tp::Function& item)
    {
        const std::string symbol = mangle(item.name);
        if (auto existing = module.lookupSymbol<func::FuncOp>(symbol))
        {
            return existing;
        }
        const tp::Function* caller = current;
        current = &item;
        llvm::SmallVector<mlir::Type> parameters;
        for (const uint32_t id : item.parameters)
        {
            parameters.push_back(required(item.locals[id].type, item.body.offset));
        }
        llvm::SmallVector<mlir::Type> results;
        if (!isVoid(item.result))
        {
            results.push_back(required(item.result, item.body.offset));
        }
        current = caller;
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToEnd(module.getBody());
        auto operation = func::FuncOp::create(builder, location, symbol, builder.getFunctionType(parameters, results));
        operation.setPrivate();
        pending.emplace_back(&item, operation);
        return operation;
    }

    llvmir::LLVMFuncOp runtime(llvm::StringRef name, llvm::ArrayRef<mlir::Type> parameters)
    {
        if (auto existing = module.lookupSymbol<llvmir::LLVMFuncOp>(name))
        {
            return existing;
        }
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToStart(module.getBody());
        const auto signature = llvmir::LLVMFunctionType::get(llvmir::LLVMVoidType::get(&context), parameters);
        return llvmir::LLVMFuncOp::create(builder, location, name, signature);
    }

    void callRuntime(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments)
    {
        llvm::SmallVector<mlir::Type> types;
        for (const mlir::Value argument : arguments)
        {
            types.push_back(argument.getType());
        }
        llvmir::CallOp::create(builder, location, runtime(name, types), arguments);
    }

    mlir::Value text(const std::string& value)
    {
        auto [entry, inserted] = texts.try_emplace(value);
        if (inserted)
        {
            mlir::OpBuilder::InsertionGuard guard(builder);
            builder.setInsertionPointToStart(module.getBody());
            const std::string data = value + '\0';
            const auto type = llvmir::LLVMArrayType::get(builder.getI8Type(), data.size());
            entry->second = llvmir::GlobalOp::create(builder, location, type, true, llvmir::Linkage::Internal,
                "splav_text_" + std::to_string(texts.size()), builder.getStringAttr(data));
        }
        return llvmir::AddressOfOp::create(builder, location, entry->second);
    }

    void emitEntryPoint(func::FuncOp entry)
    {
        mlir::OpBuilder::InsertionGuard guard(builder);
        builder.setInsertionPointToEnd(module.getBody());
        auto main =
            func::FuncOp::create(builder, location, "main", builder.getFunctionType({}, {builder.getI32Type()}));
        builder.setInsertionPointToStart(main.addEntryBlock());
        callRuntime("splav_rt_start", {});
        func::CallOp::create(builder, location, entry, mlir::ValueRange());
        const mlir::Value success = integer(builder.getI32Type(), 0);
        func::ReturnOp::create(builder, location, success);
    }

    void emitFunction(const tp::Function& item, func::FuncOp operation)
    {
        if (item.external || item.builtin || !item.foreign.empty())
        {
            current = &item;
            report(item.body.offset, "функция `" + item.name + "` пока не поддерживается бэкендом");
            operation.setPrivate();
            return;
        }
        current = &item;
        loops.clear();
        slots.assign(item.locals.size(), mlir::Value());
        frame = operation.addEntryBlock();
        operation.setPublic();
        builder.setInsertionPointToStart(frame);
        for (size_t position = 0; position < item.parameters.size(); ++position)
        {
            const uint32_t id = item.parameters[position];
            const mlir::Value place = slot(id, item.body.offset);
            builder.setInsertionPointToEnd(frame);
            store(frame->getArgument(static_cast<unsigned>(position)), place);
        }
        builder.setInsertionPointToEnd(frame);
        block(item.body);
        if (!terminated())
        {
            if (isVoid(item.result))
            {
                dialect::ReturnOp::create(builder, location, mlir::ValueRange());
            }
            else
            {
                llvmir::UnreachableOp::create(builder, location);
            }
        }
    }

    mlir::Value slot(uint32_t id, uint32_t offset)
    {
        if (id >= slots.size())
        {
            report(offset, "локальное имя вне функции пока не поддерживается бэкендом");
            return allocate(builder.getI32Type());
        }
        if (!slots[id])
        {
            slots[id] = allocate(required(current->locals[id].type, offset));
        }
        return slots[id];
    }

    void block(const tp::Node& node)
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

    void cleanups(const std::vector<uint32_t>& ids)
    {
        for (const uint32_t id : ids)
        {
            const tp::Cleanup& cleanup = current->cleanups[id];
            if (cleanup.kind != tp::CleanupKind::Deferred)
            {
                report(cleanup.body.offset, "регионы пока не поддерживаются бэкендом");
                continue;
            }
            statement(cleanup.body);
            if (terminated())
            {
                return;
            }
        }
    }

    void statement(const tp::Node& node)
    {
        switch (node.op)
        {
        case tp::Op::Block:
            block(node);
            break;
        case tp::Op::Let:
            if (!node.children.empty())
            {
                if (isVoid(node.children.front().type))
                {
                    expression(node.children.front());
                    break;
                }
                const mlir::Value value = required(node.children.front());
                store(value, slot(node.index, node.offset));
            }
            break;
        case tp::Op::Assign:
        {
            const mlir::Value place = address(node.children[0]);
            store(required(node.children[1]), place);
            break;
        }
        case tp::Op::CompoundAssign:
        {
            const tp::Node& target = node.children[0];
            const mlir::Value place = address(target);
            const mlir::Value right = required(node.children[1]);
            const mlir::Value left = load(required(target.type, target.offset), place);
            store(arithmetic(node, target.type, node.children[1].type, left, right), place);
            break;
        }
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
        case tp::Op::Defer:
            break;
        case tp::Op::Unsafe:
        case tp::Op::Scope:
            for (const tp::Node& child : node.children)
            {
                statement(child);
                if (terminated())
                {
                    break;
                }
            }
            break;
        default:
            if (node.op == tp::Op::Call && (node.text == PRINT_OUTPUT || node.text == PRINT_ERROR))
            {
                print(node, node.text == PRINT_OUTPUT ? STANDARD_OUTPUT : STANDARD_ERROR);
                break;
            }
            expression(node);
            break;
        }
    }

    void print(const tp::Node& call, uint32_t stream)
    {
        struct Part
        {
            const tp::Node* node;
            mlir::Value value;
        };
        std::vector<Part> parts;
        for (const tp::Node& argument : call.children)
        {
            const tp::Node* source = &argument;
            while (source->op == tp::Op::Borrow
                || (source->op == tp::Op::Convert && source->conversion == tp::Conversion::ShareReference))
            {
                source = &source->children.front();
            }
            if (source->type && source->type->kind == TypeKind::Str)
            {
                if (source->op != tp::Op::Literal || !source->literal
                    || !std::holds_alternative<std::string>(source->literal->value))
                {
                    unsupported(*source, "печать строк, кроме литералов, пока не поддерживается бэкендом");
                    continue;
                }
                parts.push_back(Part{source, mlir::Value()});
                continue;
            }
            parts.push_back(Part{source, required(*source)});
        }
        for (const Part& part : parts)
        {
            printPart(*part.node, part.value);
            if (terminated())
            {
                return;
            }
        }
        callRuntime("splav_rt_print_end", {integer(builder.getI32Type(), stream)});
    }

    void printPart(const tp::Node& source, mlir::Value value)
    {
        TypePtr type = source.type;
        while (type && type->kind == TypeKind::Reference && value)
        {
            type = type->inner;
            value = load(required(type, source.offset), value);
        }
        if (type && type->kind == TypeKind::Str)
        {
            const std::string& content = std::get<std::string>(source.literal->value);
            callRuntime("splav_rt_print_text", {text(content), integer(builder.getI64Type(), content.size())});
            return;
        }
        if (type && type->kind == TypeKind::Bool)
        {
            callRuntime("splav_rt_print_bool", {widened(value, false, 32)});
            return;
        }
        if (type && type->kind == TypeKind::Char)
        {
            callRuntime("splav_rt_print_char", {value});
            return;
        }
        if (type && (type->kind == TypeKind::Integer || type->kind == TypeKind::LiteralInteger))
        {
            const bool negative = isSigned(type);
            callRuntime(negative ? "splav_rt_print_signed" : "splav_rt_print_unsigned", {widened(value, negative, 64)});
            return;
        }
        report(source.offset, "печать `" + tp::typeName(source.type) + "` пока не поддерживается бэкендом");
    }

    mlir::Value widened(mlir::Value value, bool signExtend, unsigned width)
    {
        if (value.getType().getIntOrFloatBitWidth() >= width)
        {
            return value;
        }
        const mlir::Type type = builder.getIntegerType(width);
        if (signExtend)
        {
            return arith::ExtSIOp::create(builder, location, type, value);
        }
        return arith::ExtUIOp::create(builder, location, type, value);
    }

    void returning(const tp::Node& node)
    {
        std::optional<mlir::Value> result;
        if (!node.children.empty())
        {
            result = expression(node.children.front());
        }
        if (terminated())
        {
            return;
        }
        cleanups(node.cleanup);
        if (terminated())
        {
            return;
        }
        if (isVoid(current->result))
        {
            dialect::ReturnOp::create(builder, location, mlir::ValueRange());
            return;
        }
        const mlir::Value value = result ? *result : placeholder(current->result);
        dialect::ReturnOp::create(builder, location, mlir::ValueRange{value});
    }

    void jump(const tp::Node& node)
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

    bool inside(mlir::Region& region, const std::function<void()>& fill)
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

    void branch(mlir::Value condition, const std::function<void()>& then, const std::function<void()>& otherwise)
    {
        auto operation = dialect::IfOp::create(builder, location, condition);
        const bool first = inside(operation.getThenRegion(), then);
        const bool second = inside(operation.getElseRegion(), otherwise);
        if (!first && !second)
        {
            llvmir::UnreachableOp::create(builder, location);
        }
    }

    void conditional(const tp::Node& node)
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

    void whileLoop(const tp::Node& node)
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

    void rangeLoop(const tp::Node& node)
    {
        const tp::Node& range = node.children.front();
        if (range.op != tp::Op::Range || range.children.size() != 2 || node.children.size() < 2)
        {
            unsupported(node, "цикл по значению-диапазону пока не поддерживается бэкендом");
            return;
        }
        const tp::Node* pattern = node.children.size() > 2 ? &node.children[1] : nullptr;
        if (pattern != nullptr && pattern->op != tp::Op::PatternBind && pattern->op != tp::Op::PatternAny)
        {
            unsupported(*pattern, "образец в цикле пока не поддерживается бэкендом");
            return;
        }
        const TypePtr element = range.children[0].type;
        const mlir::Type type = required(element, range.offset);
        const mlir::Value first = required(range.children[0]);
        const mlir::Value last = required(range.children[1]);
        const mlir::Value counter = allocate(type);
        store(first, counter);
        const bool negative = isSigned(element);
        const auto less = negative ? arith::CmpIPredicate::slt : arith::CmpIPredicate::ult;
        const auto notGreater = negative ? arith::CmpIPredicate::sle : arith::CmpIPredicate::ule;
        mlir::Value alive;
        if (range.inclusive)
        {
            alive = allocate(builder.getI1Type());
            store(arith::CmpIOp::create(builder, location, notGreater, first, last), alive);
        }
        auto operation = dialect::LoopOp::create(builder, location);
        {
            mlir::OpBuilder::InsertionGuard guard(builder);
            builder.setInsertionPointToStart(&operation.getCondition().emplaceBlock());
            const mlir::Value condition = range.inclusive
                ? load(builder.getI1Type(), alive)
                : arith::CmpIOp::create(builder, location, less, load(type, counter), last).getResult();
            dialect::ConditionOp::create(builder, location, condition);
        }
        loops.push_back(Loop{node.text});
        inside(operation.getBody(), [&]
        {
            if (pattern != nullptr && pattern->op == tp::Op::PatternBind)
            {
                store(load(type, counter), slot(pattern->index, pattern->offset));
            }
            block(node.children.back());
        });
        loops.pop_back();
        inside(operation.getStep(), [&]
        {
            const auto advance = [&]
            {
                const mlir::Value next =
                    arith::AddIOp::create(builder, location, load(type, counter), integer(type, 1));
                store(next, counter);
            };
            if (!range.inclusive)
            {
                advance();
                return;
            }
            const mlir::Value finished =
                arith::CmpIOp::create(builder, location, arith::CmpIPredicate::eq, load(type, counter), last);
            branch(finished, [&] { store(truth(false), alive); }, advance);
        });
    }

    mlir::Value required(const tp::Node& node)
    {
        const std::optional<mlir::Value> value = expression(node);
        return value ? *value : placeholder(node.type);
    }

    mlir::Value address(const tp::Node& node)
    {
        if (node.op == tp::Op::Local)
        {
            return slot(node.index, node.offset);
        }
        if (node.op == tp::Op::Deref)
        {
            return required(node.children.front());
        }
        const mlir::Value value = required(node);
        const mlir::Value temporary = allocate(value.getType());
        store(value, temporary);
        return temporary;
    }

    std::optional<mlir::Value> expression(const tp::Node& node)
    {
        if (terminated())
        {
            return std::nullopt;
        }
        switch (node.op)
        {
        case tp::Op::Literal:
            return literal(node);
        case tp::Op::Local:
        {
            const mlir::Value place = slot(node.index, node.offset);
            return load(required(node.type, node.offset), place);
        }
        case tp::Op::Constant:
            return constant(node);
        case tp::Op::Call:
            return call(node);
        case tp::Op::Binary:
        {
            if (node.children.size() != 2)
            {
                return unsupported(node, "операция пока не поддерживается бэкендом");
            }
            const mlir::Value left = required(node.children[0]);
            const mlir::Value right = required(node.children[1]);
            if (terminated())
            {
                return std::nullopt;
            }
            return arithmetic(node, node.type, node.children[1].type, left, right);
        }
        case tp::Op::Compare:
            return comparison(node);
        case tp::Op::Negate:
            return negation(node);
        case tp::Op::BitNot:
        {
            const mlir::Value value = required(node.children.front());
            const mlir::Value ones = integer(value.getType(), ~uint64_t{0});
            return arith::XOrIOp::create(builder, location, value, ones).getResult();
        }
        case tp::Op::Not:
        {
            const mlir::Value value = required(node.children.front());
            return arith::XOrIOp::create(builder, location, value, truth(true)).getResult();
        }
        case tp::Op::And:
        case tp::Op::Or:
            return logical(node);
        case tp::Op::Cast:
            return cast(node);
        case tp::Op::Convert:
            return conversion(node);
        case tp::Op::Deref:
        {
            const mlir::Value pointer = required(node.children.front());
            return load(required(node.type, node.offset), pointer);
        }
        case tp::Op::Borrow:
            return address(node.children.front());
        case tp::Op::Unsafe:
            return expression(node.children.front());
        case tp::Op::Block:
            block(node);
            return std::nullopt;
        case tp::Op::Return:
        case tp::Op::Break:
        case tp::Op::Continue:
            statement(node);
            return std::nullopt;
        default:
            return unsupported(node, "«" + tp::opName(node.op) + "» пока не поддерживается бэкендом");
        }
    }

    std::string place(const tp::Node& node) const
    {
        return locate(current->module, node.offset);
    }

    mlir::Value literal(const tp::Node& node)
    {
        const mlir::Type type = required(node.type, node.offset);
        if (node.literal)
        {
            if (const bool* value = std::get_if<bool>(&node.literal->value))
            {
                return integer(type, *value ? 1 : 0);
            }
            if (const uint64_t* value = std::get_if<uint64_t>(&node.literal->value))
            {
                return integer(type, node.literal->negative ? 0 - *value : *value);
            }
        }
        return unsupported(node, "литерал `" + tp::typeName(node.type) + "` пока не поддерживается бэкендом");
    }

    std::optional<mlir::Value> constant(const tp::Node& node)
    {
        const auto found = constants.find(node.text);
        if (found == constants.end() || !found->second->locals.empty())
        {
            return unsupported(node, "константа `" + node.text + "` пока не поддерживается бэкендом");
        }
        const tp::Constant& item = *found->second;
        if (item.value.op != tp::Op::Literal && item.value.op != tp::Op::Negate && item.value.op != tp::Op::Constant)
        {
            return unsupported(node, "константа `" + node.text + "` пока не поддерживается бэкендом");
        }
        return expression(item.value);
    }

    mlir::Value negation(const tp::Node& node)
    {
        if (!node.type || node.type->kind != TypeKind::Integer)
        {
            return unsupported(node, "минус для `" + tp::typeName(node.type) + "` пока не поддерживается бэкендом");
        }
        const tp::Node& operand = node.children.front();
        if (isSigned(node.type) && operand.op == tp::Op::Literal && operand.literal)
        {
            if (const uint64_t* magnitude = std::get_if<uint64_t>(&operand.literal->value))
            {
                return integer(required(node.type, node.offset), 0 - *magnitude);
            }
        }
        const mlir::Value value = required(operand);
        return dialect::NegateOp::create(builder, location, value.getType(), value,
            builder.getBoolAttr(isSigned(node.type)), builder.getStringAttr(scalarName(node.type)),
            builder.getStringAttr(place(node)))
            .getResult();
    }

    std::optional<mlir::Value> call(const tp::Node& node)
    {
        const auto found = functions.find(node.text);
        if (found == functions.end())
        {
            return unsupported(node, "вызов `" + node.text + "` пока не поддерживается бэкендом");
        }
        const tp::Function& callee = *found->second;
        if (callee.external || callee.builtin || !callee.foreign.empty())
        {
            return unsupported(node, "вызов `" + node.text + "` пока не поддерживается бэкендом");
        }
        llvm::SmallVector<mlir::Value> arguments;
        for (const tp::Node& argument : node.children)
        {
            arguments.push_back(required(argument));
        }
        if (terminated())
        {
            return std::nullopt;
        }
        func::FuncOp target = require(callee);
        if (target.getFunctionType().getNumInputs() != arguments.size())
        {
            return unsupported(node, "вызов `" + node.text + "` с другим числом аргументов");
        }
        auto operation = func::CallOp::create(builder, location, target, arguments);
        if (callee.result && callee.result->kind == TypeKind::Never)
        {
            diverge();
            return std::nullopt;
        }
        if (operation.getNumResults() == 0)
        {
            return std::nullopt;
        }
        return operation.getResult(0);
    }

    mlir::Value arithmetic(
        const tp::Node& node, const TypePtr& type, const TypePtr& amount, mlir::Value left, mlir::Value right)
    {
        if (!type || (type->kind != TypeKind::Integer && type->kind != TypeKind::LiteralInteger))
        {
            report(node.offset, "арифметика `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
            return left;
        }
        const mlir::Type result = left.getType();
        const auto negative = builder.getBoolAttr(isSigned(type));
        const auto name = builder.getStringAttr(scalarName(type));
        const auto where = builder.getStringAttr(place(node));
        switch (node.operation)
        {
        case tp::Operator::Add:
            return dialect::AddOp::create(builder, location, result, left, right, negative, name, where);
        case tp::Operator::Subtract:
            return dialect::SubOp::create(builder, location, result, left, right, negative, name, where);
        case tp::Operator::Multiply:
            return dialect::MulOp::create(builder, location, result, left, right, negative, name, where);
        case tp::Operator::Divide:
            return dialect::DivOp::create(builder, location, result, left, right, negative, name, where);
        case tp::Operator::Remainder:
            return dialect::RemOp::create(builder, location, result, left, right, negative, name, where);
        case tp::Operator::WrappingAdd:
            return arith::AddIOp::create(builder, location, left, right);
        case tp::Operator::WrappingSubtract:
            return arith::SubIOp::create(builder, location, left, right);
        case tp::Operator::WrappingMultiply:
            return arith::MulIOp::create(builder, location, left, right);
        case tp::Operator::BitAnd:
            return arith::AndIOp::create(builder, location, left, right);
        case tp::Operator::BitOr:
            return arith::OrIOp::create(builder, location, left, right);
        case tp::Operator::BitXor:
            return arith::XOrIOp::create(builder, location, left, right);
        case tp::Operator::ShiftLeft:
            return dialect::ShiftLeftOp::create(
                builder, location, result, left, right, negative, builder.getBoolAttr(isSigned(amount)), name, where);
        case tp::Operator::ShiftRight:
            return dialect::ShiftRightOp::create(
                builder, location, result, left, right, negative, builder.getBoolAttr(isSigned(amount)), name, where);
        default:
            report(node.offset, "операция пока не поддерживается бэкендом");
            return left;
        }
    }

    mlir::Value comparison(const tp::Node& node)
    {
        const tp::Node* first = node.children.empty() ? nullptr : &node.children.front();
        const bool comparable = node.children.size() == 2 && first->type
            && (first->type->kind == TypeKind::Integer || first->type->kind == TypeKind::LiteralInteger
                || first->type->kind == TypeKind::Bool || first->type->kind == TypeKind::Char);
        if (!comparable)
        {
            return unsupported(node, "сравнение этого типа пока не поддерживается бэкендом");
        }
        const mlir::Value left = required(node.children[0]);
        const mlir::Value right = required(node.children[1]);
        const bool negative = isSigned(first->type);
        arith::CmpIPredicate predicate = arith::CmpIPredicate::eq;
        switch (node.operation)
        {
        case tp::Operator::Equal:
            break;
        case tp::Operator::NotEqual:
            predicate = arith::CmpIPredicate::ne;
            break;
        case tp::Operator::Less:
            predicate = negative ? arith::CmpIPredicate::slt : arith::CmpIPredicate::ult;
            break;
        case tp::Operator::LessEqual:
            predicate = negative ? arith::CmpIPredicate::sle : arith::CmpIPredicate::ule;
            break;
        case tp::Operator::Greater:
            predicate = negative ? arith::CmpIPredicate::sgt : arith::CmpIPredicate::ugt;
            break;
        default:
            predicate = negative ? arith::CmpIPredicate::sge : arith::CmpIPredicate::uge;
            break;
        }
        return arith::CmpIOp::create(builder, location, predicate, left, right);
    }

    mlir::Value logical(const tp::Node& node)
    {
        const mlir::Value result = allocate(builder.getI1Type());
        const mlir::Value left = required(node.children[0]);
        store(left, result);
        const auto evaluateRight = [&] { store(required(node.children[1]), result); };
        const auto keep = [] {};
        if (node.op == tp::Op::And)
        {
            branch(left, evaluateRight, keep);
        }
        else
        {
            branch(left, keep, evaluateRight);
        }
        return load(builder.getI1Type(), result);
    }

    mlir::Value cast(const tp::Node& node)
    {
        const tp::Node& source = node.children.front();
        const TypePtr from = source.type;
        const TypePtr to = node.type;
        const auto integral = [](const TypePtr& type)
        { return type && (type->kind == TypeKind::Integer || type->kind == TypeKind::LiteralInteger); };
        if (!from || !to)
        {
            return unsupported(node, "приведение пока не поддерживается бэкендом");
        }
        if (to->kind == TypeKind::Char && from->kind == TypeKind::Char)
        {
            return required(source);
        }
        if (integral(to) && from->kind == TypeKind::Bool)
        {
            return widened(required(source), false, required(to, node.offset).getIntOrFloatBitWidth());
        }
        if (integral(to) && (integral(from) || from->kind == TypeKind::Char))
        {
            const mlir::Value value = required(source);
            return dialect::CastOp::create(builder, location, required(to, node.offset), value,
                builder.getBoolAttr(isSigned(from)), builder.getBoolAttr(isSigned(to)),
                builder.getStringAttr(scalarName(to)), builder.getStringAttr(place(node)))
                .getResult();
        }
        if (to->kind == TypeKind::Char && integral(from))
        {
            const mlir::Value value = required(source);
            return dialect::CharCastOp::create(builder, location, builder.getI32Type(), value,
                builder.getBoolAttr(isSigned(from)), builder.getStringAttr(place(node)))
                .getResult();
        }
        return unsupported(node, "приведение к `" + tp::typeName(to) + "` пока не поддерживается бэкендом");
    }

    std::optional<mlir::Value> conversion(const tp::Node& node)
    {
        const tp::Node& source = node.children.front();
        switch (node.conversion)
        {
        case tp::Conversion::Never:
            expression(source);
            if (!terminated())
            {
                diverge();
            }
            return std::nullopt;
        case tp::Conversion::ShareReference:
            return expression(source);
        default:
            return unsupported(node, "преобразование к `" + tp::typeName(node.type) + "` пока не поддерживается");
        }
    }

    mlir::MLIRContext& context;
    const tp::Program& program;
    const Locator& locate;
    mlir::OpBuilder builder;
    mlir::Location location;
    mlir::Block* frame = nullptr;
    mlir::ModuleOp module;
    std::map<std::string, const tp::Function*> functions;
    std::map<std::string, const tp::Constant*> constants;
    std::map<std::string, llvmir::GlobalOp> texts;
    std::vector<std::pair<const tp::Function*, func::FuncOp>> pending;
    std::vector<mlir::Value> slots;
    std::vector<Loop> loops;
    std::vector<Failure> failures;
    const tp::Function* current = nullptr;
};

}

Emitted emit(
    mlir::MLIRContext& context, const tp::Program& program, const std::string& entryModule, const Locator& locate)
{
    return Emitter(context, program, locate).run(entryModule);
}

}
