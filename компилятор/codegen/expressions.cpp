#include "codegen/emission.hpp"

#include "dialect/splav_ops.hpp"

#include <algorithm>

namespace splav::codegen
{

namespace
{

namespace arith = mlir::arith;
namespace func = mlir::func;
namespace llvmir = mlir::LLVM;

constexpr std::string_view PRINT_OUTPUT = "ядро.консоль::печать";
constexpr std::string_view PRINT_ERROR = "ядро.консоль::ошибка";
constexpr std::string_view ALLOCATE = "ядро.прелюдия::Регион.выделить[";
constexpr std::string_view ALLOCATE_SLICE = "ядро.прелюдия::Регион.выделитьСрез[";
constexpr std::string_view STRING_BYTES = "ядро.прелюдия::стр.байты";
constexpr uint32_t STANDARD_OUTPUT = 1;
constexpr uint32_t STANDARD_ERROR = 2;

bool checkedOperator(tp::Operator operation)
{
    return operation == tp::Operator::CheckedAdd || operation == tp::Operator::CheckedSubtract
        || operation == tp::Operator::CheckedMultiply;
}

arith::CmpIPredicate integerPredicate(tp::Operator operation, bool isSigned)
{
    switch (operation)
    {
    case tp::Operator::Equal:
        return arith::CmpIPredicate::eq;
    case tp::Operator::NotEqual:
        return arith::CmpIPredicate::ne;
    case tp::Operator::Less:
        return isSigned ? arith::CmpIPredicate::slt : arith::CmpIPredicate::ult;
    case tp::Operator::LessEqual:
        return isSigned ? arith::CmpIPredicate::sle : arith::CmpIPredicate::ule;
    case tp::Operator::Greater:
        return isSigned ? arith::CmpIPredicate::sgt : arith::CmpIPredicate::ugt;
    default:
        return isSigned ? arith::CmpIPredicate::sge : arith::CmpIPredicate::uge;
    }
}

class ExpandedType
{
public:
    ExpandedType(std::set<std::string>& expanding, const TypePtr& type)
        : types(expanding), name(type->kind == TypeKind::Named ? tp::typeName(type) : std::string())
    {
    }

    ~ExpandedType()
    {
        types.erase(name);
    }

    ExpandedType(const ExpandedType&) = delete;
    ExpandedType& operator=(const ExpandedType&) = delete;

private:
    std::set<std::string>& types;
    std::string name;
};

arith::CmpFPredicate floatPredicate(tp::Operator operation)
{
    switch (operation)
    {
    case tp::Operator::Equal:
        return arith::CmpFPredicate::OEQ;
    case tp::Operator::NotEqual:
        return arith::CmpFPredicate::UNE;
    case tp::Operator::Less:
        return arith::CmpFPredicate::OLT;
    case tp::Operator::LessEqual:
        return arith::CmpFPredicate::OLE;
    case tp::Operator::Greater:
        return arith::CmpFPredicate::OGT;
    default:
        return arith::CmpFPredicate::OGE;
    }
}

}

mlir::Value Emitter::required(const tp::Node& node)
{
    if (const std::optional<mlir::Value> value = expression(node))
    {
        return *value;
    }
    if (terminated())
    {
        builder.createBlock(builder.getInsertionBlock()->getParent());
    }
    if (isAggregate(node.type))
    {
        return allocate(node.type, node.offset);
    }
    const mlir::Type type = scalarType(node.type);
    if (!type || !llvm::isa<mlir::IntegerType>(type))
    {
        return integer(builder.getI32Type(), 0);
    }
    return integer(type, 0);
}

bool Emitter::isPlace(const tp::Node& node)
{
    return node.op == tp::Op::Local || node.op == tp::Op::Field || node.op == tp::Op::Element
        || node.op == tp::Op::Deref;
}

mlir::Value Emitter::address(const tp::Node& node)
{
    switch (node.op)
    {
    case tp::Op::Local:
        return slot(node.index, node.offset);
    case tp::Op::Deref:
        if (node.conversion != tp::Conversion::None)
        {
            report(node.offset, "`Уник` и сырые указатели пока не поддерживаются бэкендом");
        }
        return required(node.children.front());
    case tp::Op::Field:
    {
        const tp::Node& object = node.children.front();
        const mlir::Value base = address(object);
        return fieldAddress(base, object.type, node.index, node.offset);
    }
    case tp::Op::Element:
        return elementAddress(node);
    default:
    {
        const std::optional<mlir::Value> value = expression(node);
        if (!value)
        {
            return allocateBytes(Layout{16, 16});
        }
        return temporary(*value, node.type, node.offset);
    }
    }
}

std::optional<mlir::Value> Emitter::expression(const tp::Node& node)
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
    case tp::Op::Field:
    case tp::Op::Element:
    case tp::Op::Deref:
    {
        const mlir::Value source = address(node);
        if (isVoid(node.type))
        {
            return std::nullopt;
        }
        return loadValue(source, node.type, node.offset);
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
        if (checkedOperator(node.operation))
        {
            return checkedArithmetic(node);
        }
        const mlir::Value left = required(node.children[0]);
        const mlir::Value right = required(node.children[1]);
        if (terminated())
        {
            return std::nullopt;
        }
        if (isFloat(node.type))
        {
            return floatArithmetic(node, left, right);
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
    case tp::Op::Borrow:
        return address(node.children.front());
    case tp::Op::Unsafe:
        return expression(node.children.front());
    case tp::Op::Struct:
        return structure(node);
    case tp::Op::Tuple:
        if (isVoid(node.type))
        {
            return std::nullopt;
        }
        return tuple(node);
    case tp::Op::Array:
        return array(node);
    case tp::Op::Variant:
        return variant(node);
    case tp::Op::Slice:
        return slice(node);
    case tp::Op::Intrinsic:
        if (node.text == "разделить")
        {
            return split(node);
        }
        return unsupported(node, "`" + node.text + "` пока не поддерживается бэкендом");
    case tp::Op::Length:
        return length(node);
    case tp::Op::Member:
        return membership(node);
    case tp::Op::Match:
        return match(node);
    case tp::Op::Matches:
        return matches(node);
    case tp::Op::Try:
        return attempt(node);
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

mlir::Value Emitter::literal(const tp::Node& node)
{
    if (!node.literal)
    {
        return unsupported(node, "литерал `" + tp::typeName(node.type) + "` пока не поддерживается бэкендом");
    }
    if (const std::string* value = std::get_if<std::string>(&node.literal->value))
    {
        if (node.type && node.type->kind == TypeKind::Str)
        {
            return stringLiteral(*value);
        }
        return unsupported(node, "литерал `" + tp::typeName(node.type) + "` пока не поддерживается бэкендом");
    }
    const mlir::Type type = requiredType(node.type, node.offset);
    const bool negative = node.literal->negative;
    if (const auto real = llvm::dyn_cast<mlir::FloatType>(type))
    {
        double value = 0;
        if (const double* stored = std::get_if<double>(&node.literal->value))
        {
            value = *stored;
        }
        else if (const uint64_t* magnitude = std::get_if<uint64_t>(&node.literal->value))
        {
            value = static_cast<double>(*magnitude);
        }
        value = negative ? -value : value;
        if (real.isF32())
        {
            value = static_cast<double>(static_cast<float>(value));
        }
        return arith::ConstantOp::create(builder, location, builder.getFloatAttr(real, value));
    }
    if (const bool* value = std::get_if<bool>(&node.literal->value))
    {
        return integer(type, *value ? 1 : 0);
    }
    if (const uint64_t* value = std::get_if<uint64_t>(&node.literal->value))
    {
        return integer(type, negative ? 0 - *value : *value);
    }
    return unsupported(node, "литерал `" + tp::typeName(node.type) + "` пока не поддерживается бэкендом");
}

mlir::Value Emitter::stringLiteral(const std::string& value)
{
    return fatPointer(text(value), word(value.size()));
}

std::optional<mlir::Value> Emitter::constant(const tp::Node& node)
{
    const auto found = constants.find(node.text);
    if (found == constants.end() || !found->second->locals.empty())
    {
        return unsupported(node, "константа `" + node.text + "` пока не поддерживается бэкендом");
    }
    return expression(found->second->value);
}

bool Emitter::printing(const tp::Node& node) const
{
    return node.op == tp::Op::Call && (node.text == PRINT_OUTPUT || node.text == PRINT_ERROR);
}

void Emitter::print(const tp::Node& node, uint32_t stream)
{
    std::vector<std::pair<const tp::Node*, mlir::Value>> parts;
    for (const tp::Node& argument : node.children)
    {
        const tp::Node* source = &argument;
        while (source->op == tp::Op::Borrow
            || (source->op == tp::Op::Convert && source->conversion == tp::Conversion::ShareReference))
        {
            source = &source->children.front();
        }
        const mlir::Value value = required(*source);
        parts.emplace_back(source, value);
    }
    if (terminated())
    {
        return;
    }
    for (const auto& [source, value] : parts)
    {
        printValue(*source, value);
    }
    callRuntime("splav_rt_print_end", {integer(builder.getI32Type(), stream)});
}

void Emitter::printValue(const tp::Node& source, mlir::Value value)
{
    TypePtr type = source.type;
    while (type && type->kind == TypeKind::Reference)
    {
        type = type->inner;
        if (!isAggregate(type))
        {
            value = load(requiredType(type, source.offset), value);
        }
    }
    if (type && type->kind == TypeKind::Str)
    {
        callRuntime("splav_rt_print_text", {dataOf(value), lengthOf(value)});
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
    if (isInteger(type) && scalarType(type))
    {
        const bool negative = isSigned(type);
        callRuntime(negative ? "splav_rt_print_signed" : "splav_rt_print_unsigned", {widened(value, negative, 64)});
        return;
    }
    if (isFloat(type) && scalarType(type))
    {
        const bool single = value.getType().isF32();
        if (single)
        {
            value = arith::ExtFOp::create(builder, location, builder.getF64Type(), value);
        }
        callRuntime("splav_rt_print_float", {value, integer(builder.getI32Type(), single ? 1 : 0)});
        return;
    }
    report(source.offset, "печать `" + tp::typeName(source.type) + "` пока не поддерживается бэкендом");
}

mlir::Value Emitter::widened(mlir::Value value, bool signExtend, unsigned width)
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

mlir::Value Emitter::currentRegion(uint32_t offset)
{
    if (regions.empty())
    {
        report(offset, "регион вне функции с `требует Регион` пока не поддерживается бэкендом");
        return null();
    }
    return regions.back();
}

std::optional<mlir::Value> Emitter::intrinsic(const tp::Node& node, const tp::Function& callee)
{
    const std::string_view name = callee.name;
    if (name.starts_with(ALLOCATE) && node.children.size() == 1 && callee.parameters.size() == 1)
    {
        const TypePtr& type = callee.locals[callee.parameters.front()].type;
        const mlir::Value value = required(node.children.front());
        const Layout shape = layout(type);
        const mlir::Value region = currentRegion(node.offset);
        const mlir::Value result = dialect::RegionAllocateOp::create(builder, location, pointerType(), region, word(1),
            builder.getI64IntegerAttr(static_cast<int64_t>(shape.size)),
            builder.getI64IntegerAttr(static_cast<int64_t>(shape.align)), placeAttribute(node));
        storeValue(result, value, type);
        return result;
    }
    if (name.starts_with(ALLOCATE_SLICE) && node.children.size() == 1 && node.type && node.type->inner)
    {
        const mlir::Value count = required(node.children.front());
        const Layout shape = layout(node.type->inner);
        const mlir::Value region = currentRegion(node.offset);
        const mlir::Value data = dialect::RegionAllocateOp::create(builder, location, pointerType(), region, count,
            builder.getI64IntegerAttr(static_cast<int64_t>(shape.size)),
            builder.getI64IntegerAttr(static_cast<int64_t>(shape.align)), placeAttribute(node));
        return fatPointer(data, count);
    }
    if (name == STRING_BYTES && node.children.size() == 1)
    {
        return required(node.children.front());
    }
    return unsupported(node, "вызов `" + node.text + "` пока не поддерживается бэкендом");
}

std::optional<mlir::Value> Emitter::call(const tp::Node& node)
{
    if (printing(node))
    {
        print(node, node.text == PRINT_OUTPUT ? STANDARD_OUTPUT : STANDARD_ERROR);
        if (terminated() || isVoid(node.type))
        {
            return std::nullopt;
        }
        return makeVariant(node.type, 0, {}, node.offset);
    }
    const auto found = functions.find(node.text);
    if (found == functions.end())
    {
        return unsupported(node, "вызов `" + node.text + "` пока не поддерживается бэкендом");
    }
    const tp::Function& callee = *found->second;
    if (callee.external || callee.builtin || !callee.foreign.empty())
    {
        return intrinsic(node, callee);
    }
    llvm::SmallVector<mlir::Value> values;
    for (const tp::Node& argument : node.children)
    {
        values.push_back(required(argument));
    }
    if (terminated())
    {
        return std::nullopt;
    }
    func::FuncOp target = require(callee);
    llvm::SmallVector<mlir::Value> arguments;
    mlir::Value result;
    if (!isVoid(callee.result) && isAggregate(callee.result))
    {
        result = allocate(callee.result, node.offset);
        arguments.push_back(result);
    }
    if (callee.regionParameter)
    {
        arguments.push_back(currentRegion(node.offset));
    }
    arguments.append(values.begin(), values.end());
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
    if (result)
    {
        return result;
    }
    if (operation.getNumResults() == 0)
    {
        return std::nullopt;
    }
    return operation.getResult(0);
}

mlir::Value Emitter::arithmetic(
    const tp::Node& node, const TypePtr& type, const TypePtr& amount, mlir::Value left, mlir::Value right)
{
    if (!isInteger(type))
    {
        report(node.offset, "арифметика `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return left;
    }
    const mlir::Type result = left.getType();
    const auto negative = builder.getBoolAttr(isSigned(type));
    const auto name = builder.getStringAttr(type->kind == TypeKind::Integer ? type->builtin : "ц64");
    const auto where = placeAttribute(node);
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

mlir::Value Emitter::floatArithmetic(const tp::Node& node, mlir::Value left, mlir::Value right)
{
    switch (node.operation)
    {
    case tp::Operator::Add:
        return arith::AddFOp::create(builder, location, left, right);
    case tp::Operator::Subtract:
        return arith::SubFOp::create(builder, location, left, right);
    case tp::Operator::Multiply:
        return arith::MulFOp::create(builder, location, left, right);
    case tp::Operator::Divide:
        return arith::DivFOp::create(builder, location, left, right);
    case tp::Operator::Remainder:
        return arith::RemFOp::create(builder, location, left, right);
    default:
        report(node.offset, "операция пока не поддерживается бэкендом");
        return left;
    }
}

mlir::Value Emitter::checkedArithmetic(const tp::Node& node)
{
    const TypePtr type = node.type && node.type->kind == TypeKind::Optional ? node.type->inner : TypePtr();
    if (!isInteger(type))
    {
        return unsupported(node, "проверяемая арифметика этого типа пока не поддерживается бэкендом");
    }
    mlir::Value present = truth(true);
    const auto operand = [&](const tp::Node& child) -> mlir::Value
    {
        const mlir::Value value = required(child);
        if (!child.type || child.type->kind != TypeKind::Optional)
        {
            return value;
        }
        const mlir::Value tag = load(builder.getI8Type(), value);
        const mlir::Value filled =
            arith::CmpIOp::create(builder, location, arith::CmpIPredicate::ne, tag, integer(builder.getI8Type(), 0));
        present = arith::AndIOp::create(builder, location, present, filled);
        const std::optional<Variants> shape = variants(child.type);
        return load(requiredType(type, child.offset), at(value, shape->offsets[1][0]));
    };
    const mlir::Value left = operand(node.children[0]);
    const mlir::Value right = operand(node.children[1]);
    const bool negative = isSigned(type);
    const auto pair = llvmir::LLVMStructType::getLiteral(&context, {left.getType(), builder.getI1Type()});
    mlir::Value computed;
    if (node.operation == tp::Operator::CheckedAdd)
    {
        computed = negative ? llvmir::SAddWithOverflowOp::create(builder, location, pair, left, right).getResult()
                            : llvmir::UAddWithOverflowOp::create(builder, location, pair, left, right).getResult();
    }
    else if (node.operation == tp::Operator::CheckedSubtract)
    {
        computed = negative ? llvmir::SSubWithOverflowOp::create(builder, location, pair, left, right).getResult()
                            : llvmir::USubWithOverflowOp::create(builder, location, pair, left, right).getResult();
    }
    else
    {
        computed = negative ? llvmir::SMulWithOverflowOp::create(builder, location, pair, left, right).getResult()
                            : llvmir::UMulWithOverflowOp::create(builder, location, pair, left, right).getResult();
    }
    const mlir::Value value = llvmir::ExtractValueOp::create(builder, location, computed, 0);
    const mlir::Value overflow = llvmir::ExtractValueOp::create(builder, location, computed, 1);
    const mlir::Value fitting = arith::XOrIOp::create(builder, location, overflow, truth(true));
    present = arith::AndIOp::create(builder, location, present, fitting);
    const mlir::Value result = allocate(node.type, node.offset);
    zeroBytes(result, layout(node.type).size);
    const std::optional<Variants> shape = variants(node.type);
    store(widened(present, false, 8), result);
    store(value, at(result, shape->offsets[1][0]));
    return result;
}

mlir::Value Emitter::negation(const tp::Node& node)
{
    const tp::Node& operand = node.children.front();
    if (isFloat(node.type) && scalarType(node.type))
    {
        return arith::NegFOp::create(builder, location, required(operand));
    }
    if (!node.type || node.type->kind != TypeKind::Integer)
    {
        return unsupported(node, "минус для `" + tp::typeName(node.type) + "` пока не поддерживается бэкендом");
    }
    if (isSigned(node.type) && operand.op == tp::Op::Literal && operand.literal)
    {
        if (const uint64_t* magnitude = std::get_if<uint64_t>(&operand.literal->value))
        {
            return integer(requiredType(node.type, node.offset), 0 - *magnitude);
        }
    }
    const mlir::Value value = required(operand);
    return dialect::NegateOp::create(builder, location, value.getType(), value,
        builder.getBoolAttr(isSigned(node.type)), builder.getStringAttr(node.type->builtin), placeAttribute(node))
        .getResult();
}

mlir::Value Emitter::compareScalars(tp::Operator operation, const TypePtr& type, mlir::Value left, mlir::Value right)
{
    if (llvm::isa<mlir::FloatType>(left.getType()))
    {
        return arith::CmpFOp::create(builder, location, floatPredicate(operation), left, right);
    }
    return arith::CmpIOp::create(builder, location, integerPredicate(operation, isSigned(type)), left, right);
}

mlir::Value Emitter::equalValues(mlir::Value left, mlir::Value right, const TypePtr& type, uint32_t offset)
{
    if (type && type->kind == TypeKind::Reference)
    {
        const TypePtr& referent = type->inner;
        if (!isAggregate(referent))
        {
            left = load(requiredType(referent, offset), left);
            right = load(requiredType(referent, offset), right);
        }
        return equalValues(left, right, referent, offset);
    }
    if (niche(type))
    {
        const mlir::Value empty = llvmir::ICmpOp::create(builder, location, llvmir::ICmpPredicate::eq, left, null());
        const mlir::Value missing = llvmir::ICmpOp::create(builder, location, llvmir::ICmpPredicate::eq, right, null());
        const mlir::Value same = arith::CmpIOp::create(builder, location, arith::CmpIPredicate::eq, empty, missing);
        return conjunction(same, [&]
        {
            const mlir::Value result = allocateScalar(builder.getI1Type());
            store(truth(true), result);
            const mlir::Value filled = arith::XOrIOp::create(builder, location, empty, truth(true));
            when(filled, [&] { store(equalValues(left, right, type->inner, offset), result); });
            return load(builder.getI1Type(), result);
        });
    }
    if (!isAggregate(type))
    {
        const mlir::Type scalar = scalarType(type);
        if (!scalar || llvm::isa<llvmir::LLVMPointerType>(scalar))
        {
            report(offset, "сравнение `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
            return truth(false);
        }
        return compareScalars(tp::Operator::Equal, type, left, right);
    }
    const auto part = [&](uint64_t bytes, const TypePtr& item) -> mlir::Value
    {
        mlir::Value first = at(left, bytes);
        mlir::Value second = at(right, bytes);
        if (!isAggregate(item))
        {
            first = load(requiredType(item, offset), first);
            second = load(requiredType(item, offset), second);
        }
        return equalValues(first, second, item, offset);
    };
    if (type->kind == TypeKind::Str)
    {
        const mlir::Value order = callRuntime("splav_rt_compare_text",
            {dataOf(left), lengthOf(left), dataOf(right), lengthOf(right)}, builder.getI32Type());
        return arith::CmpIOp::create(
            builder, location, arith::CmpIPredicate::eq, order, integer(builder.getI32Type(), 0));
    }
    if (type->kind == TypeKind::Tuple)
    {
        const std::vector<uint64_t> offsets = tupleOffsets(type);
        mlir::Value equal = truth(true);
        for (size_t index = 0; index < type->arguments.size(); ++index)
        {
            equal = conjunction(equal, [&] { return part(offsets[index], type->arguments[index]); });
        }
        return equal;
    }
    if (type->kind == TypeKind::Slice)
    {
        const mlir::Value count = lengthOf(left);
        const mlir::Value same =
            arith::CmpIOp::create(builder, location, arith::CmpIPredicate::eq, count, lengthOf(right));
        return conjunction(
            same, [&] { return equalElements(dataOf(left), dataOf(right), count, type->inner, offset); });
    }
    if (type->kind == TypeKind::Array)
    {
        const uint64_t step = stride(type->inner);
        const uint64_t count = step == 0 ? 0 : layout(type).size / step;
        return equalElements(left, right, word(count), type->inner, offset);
    }
    if (type->kind == TypeKind::Named && !comparing.insert(tp::typeName(type)).second)
    {
        report(offset, "сравнение рекурсивного типа `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return truth(false);
    }
    const ExpandedType expanded(comparing, type);
    const tp::TypeEntry* info = entry(type);
    if (info != nullptr && !info->enumeration && !info->columns)
    {
        mlir::Value equal = truth(true);
        for (const tp::Field& field : info->fields)
        {
            if (!isVoid(field.type))
            {
                equal = conjunction(equal, [&] { return part(field.offset, field.type); });
            }
        }
        return equal;
    }
    const std::optional<Variants> shape = variants(type);
    if (!shape)
    {
        report(offset, "сравнение `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return truth(false);
    }
    const mlir::Type tag = builder.getIntegerType(static_cast<unsigned>(shape->tagBytes * 8));
    const mlir::Value first = load(tag, left);
    const mlir::Value second = load(tag, right);
    const mlir::Value same = arith::CmpIOp::create(builder, location, arith::CmpIPredicate::eq, first, second);
    return conjunction(same, [&]
    {
        mlir::Value equal = truth(true);
        for (size_t index = 0; index < shape->payload.size(); ++index)
        {
            for (size_t item = 0; item < shape->payload[index].size(); ++item)
            {
                const TypePtr& stored = shape->payload[index][item];
                if (isVoid(stored))
                {
                    continue;
                }
                const mlir::Value holder = allocateScalar(builder.getI1Type());
                store(equal, holder);
                const mlir::Value chosen =
                    arith::CmpIOp::create(builder, location, arith::CmpIPredicate::eq, first, integer(tag, index));
                when(conjunction(equal, [&] { return chosen; }),
                    [&] { store(part(shape->offsets[index][item], stored), holder); });
                equal = load(builder.getI1Type(), holder);
            }
        }
        return equal;
    });
}

mlir::Value Emitter::equalElements(
    mlir::Value left, mlir::Value right, mlir::Value count, const TypePtr& element, uint32_t offset)
{
    const mlir::Value equal = allocateScalar(builder.getI1Type());
    store(truth(true), equal);
    countedLoop({}, word(0), count, builtinType("разм"), false, [&](mlir::Value index)
    {
        const mlir::Value bytes = arith::MulIOp::create(builder, location, index, word(stride(element)));
        mlir::Value first = at(left, bytes);
        mlir::Value second = at(right, bytes);
        if (!isAggregate(element))
        {
            first = load(requiredType(element, offset), first);
            second = load(requiredType(element, offset), second);
        }
        const mlir::Value same = equalValues(first, second, element, offset);
        const mlir::Value before = load(builder.getI1Type(), equal);
        store(arith::AndIOp::create(builder, location, before, same), equal);
    });
    return load(builder.getI1Type(), equal);
}

bool Emitter::unitVariant(const tp::Node& node)
{
    return node.op == tp::Op::Variant && node.children.empty();
}

mlir::Value Emitter::holdsVariant(mlir::Value value, const TypePtr& type, uint32_t index, uint32_t offset)
{
    if (niche(type))
    {
        const auto predicate = index == 0 ? llvmir::ICmpPredicate::eq : llvmir::ICmpPredicate::ne;
        return llvmir::ICmpOp::create(builder, location, predicate, value, null());
    }
    const std::optional<Variants> shape = variants(type);
    if (!shape)
    {
        report(offset, "сравнение `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return truth(false);
    }
    const mlir::Type tag = builder.getIntegerType(static_cast<unsigned>(shape->tagBytes * 8));
    return arith::CmpIOp::create(builder, location, arith::CmpIPredicate::eq, load(tag, value), integer(tag, index));
}

mlir::Value Emitter::comparison(const tp::Node& node)
{
    if (node.children.size() != 2 || !node.children.front().type)
    {
        return unsupported(node, "сравнение этого типа пока не поддерживается бэкендом");
    }
    const TypePtr type = node.children.front().type;
    const mlir::Value left = required(node.children[0]);
    const mlir::Value right = required(node.children[1]);
    const bool equality = node.operation == tp::Operator::Equal || node.operation == tp::Operator::NotEqual;
    const bool leftUnit = unitVariant(node.children[0]);
    if (equality && (leftUnit || unitVariant(node.children[1])))
    {
        const tp::Node& unit = node.children[leftUnit ? 0 : 1];
        mlir::Value equal = holdsVariant(leftUnit ? right : left, type, unit.index, node.offset);
        if (node.operation == tp::Operator::NotEqual)
        {
            equal = arith::XOrIOp::create(builder, location, equal, truth(true));
        }
        return equal;
    }
    if (type->kind == TypeKind::Str && !equality)
    {
        const mlir::Value order = callRuntime("splav_rt_compare_text",
            {dataOf(left), lengthOf(left), dataOf(right), lengthOf(right)}, builder.getI32Type());
        return arith::CmpIOp::create(
            builder, location, integerPredicate(node.operation, true), order, integer(builder.getI32Type(), 0));
    }
    if (isAggregate(type) || type->kind == TypeKind::Reference || niche(type))
    {
        if (!equality)
        {
            return unsupported(node, "порядок `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        }
        comparing.clear();
        mlir::Value equal = equalValues(left, right, type, node.offset);
        if (node.operation == tp::Operator::NotEqual)
        {
            equal = arith::XOrIOp::create(builder, location, equal, truth(true));
        }
        return equal;
    }
    const mlir::Type scalar = scalarType(type);
    if (!scalar || llvm::isa<llvmir::LLVMPointerType>(scalar))
    {
        return unsupported(node, "сравнение этого типа пока не поддерживается бэкендом");
    }
    return compareScalars(node.operation, type, left, right);
}

mlir::Value Emitter::logical(const tp::Node& node)
{
    const mlir::Value result = allocateScalar(builder.getI1Type());
    const mlir::Value left = required(node.children[0]);
    store(left, result);
    const auto evaluateRight = [&]
    {
        const mlir::Value right = required(node.children[1]);
        store(right, result);
    };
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

mlir::Value Emitter::cast(const tp::Node& node)
{
    const tp::Node& source = node.children.front();
    const TypePtr from = source.type;
    const TypePtr to = node.type;
    if (!from || !to || !scalarType(to))
    {
        return unsupported(node, "приведение пока не поддерживается бэкендом");
    }
    if (to->kind == TypeKind::Char && from->kind == TypeKind::Char)
    {
        return required(source);
    }
    const mlir::Type target = scalarType(to);
    if (isInteger(to) && from->kind == TypeKind::Bool)
    {
        return widened(required(source), false, target.getIntOrFloatBitWidth());
    }
    if (isInteger(to) && (isInteger(from) || from->kind == TypeKind::Char))
    {
        const mlir::Value value = required(source);
        return dialect::CastOp::create(builder, location, target, value, builder.getBoolAttr(isSigned(from)),
            builder.getBoolAttr(isSigned(to)), builder.getStringAttr(to->builtin), placeAttribute(node))
            .getResult();
    }
    if (to->kind == TypeKind::Char && isInteger(from))
    {
        const mlir::Value value = required(source);
        return dialect::CharCastOp::create(
            builder, location, builder.getI32Type(), value, builder.getBoolAttr(isSigned(from)), placeAttribute(node))
            .getResult();
    }
    if (isFloat(to) && isInteger(from))
    {
        const mlir::Value value = required(source);
        mlir::Value wide = isSigned(from)
            ? arith::SIToFPOp::create(builder, location, builder.getF64Type(), value).getResult()
            : arith::UIToFPOp::create(builder, location, builder.getF64Type(), value).getResult();
        if (target.isF32())
        {
            wide = arith::TruncFOp::create(builder, location, target, wide);
        }
        return wide;
    }
    if (isFloat(to) && isFloat(from) && scalarType(from))
    {
        const mlir::Value value = required(source);
        if (value.getType() == target)
        {
            return value;
        }
        if (target.isF64())
        {
            return arith::ExtFOp::create(builder, location, target, value);
        }
        return arith::TruncFOp::create(builder, location, target, value);
    }
    if (isInteger(to) && isFloat(from) && scalarType(from))
    {
        mlir::Value value = required(source);
        const bool single = value.getType().isF32();
        if (single)
        {
            value = arith::ExtFOp::create(builder, location, builder.getF64Type(), value);
        }
        return dialect::FloatToIntOp::create(builder, location, target, value, builder.getBoolAttr(isSigned(to)),
            builder.getBoolAttr(single), builder.getStringAttr(to->builtin), placeAttribute(node))
            .getResult();
    }
    return unsupported(node, "приведение к `" + tp::typeName(to) + "` пока не поддерживается бэкендом");
}

std::optional<mlir::Value> Emitter::conversion(const tp::Node& node)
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
    case tp::Conversion::ShareSlice:
    case tp::Conversion::DropSentinel:
        return expression(source);
    case tp::Conversion::Reference:
        return address(source);
    case tp::Conversion::Some:
    {
        const mlir::Value value = required(source);
        return makeVariant(node.type, 1, {value}, node.offset);
    }
    case tp::Conversion::Result:
    {
        const std::optional<Variants> from = variants(source.type);
        const std::optional<Variants> to = variants(node.type);
        const mlir::Value value = required(source);
        if (!from || !to || from->offsets.size() != to->offsets.size())
        {
            return unsupported(node, "преобразование итога пока не поддерживается бэкендом");
        }
        const mlir::Value result = allocate(node.type, node.offset);
        zeroBytes(result, layout(node.type).size);
        const mlir::Value tag = load(builder.getI8Type(), value);
        store(tag, result);
        for (size_t index = 0; index < from->payload.size(); ++index)
        {
            for (size_t item = 0; item < from->payload[index].size() && item < to->payload[index].size(); ++item)
            {
                const TypePtr& type = to->payload[index][item];
                if (isVoid(type) || isVoid(from->payload[index][item]))
                {
                    continue;
                }
                const mlir::Value chosen = arith::CmpIOp::create(
                    builder, location, arith::CmpIPredicate::eq, tag, integer(builder.getI8Type(), index));
                when(chosen, [&] {
                    copyBytes(
                        at(result, to->offsets[index][item]), at(value, from->offsets[index][item]), layout(type).size);
                });
            }
        }
        return result;
    }
    default:
        return unsupported(node, "преобразование к `" + tp::typeName(node.type) + "` пока не поддерживается");
    }
}

std::optional<mlir::Value> Emitter::attempt(const tp::Node& node)
{
    const tp::Node& operand = node.children.front();
    const std::optional<Variants> shape = variants(operand.type);
    const std::optional<Variants> result = variants(current->result);
    const mlir::Value value = required(operand);
    if (terminated())
    {
        return std::nullopt;
    }
    if (!shape || !result || shape->offsets.size() != 2 || result->offsets.size() != 2)
    {
        return unsupported(node, "`попытка` этого типа пока не поддерживается бэкендом");
    }
    constexpr uint64_t success = 0;
    constexpr uint64_t failure = 1;
    const mlir::Value tag = load(builder.getI8Type(), value);
    const mlir::Value failed =
        arith::CmpIOp::create(builder, location, arith::CmpIPredicate::ne, tag, integer(builder.getI8Type(), success));
    when(failed, [&]
    {
        const mlir::Value error = allocate(current->result, node.offset);
        zeroBytes(error, layout(current->result).size);
        store(integer(builder.getI8Type(), failure), error);
        if (!shape->payload[failure].empty() && !result->payload[failure].empty())
        {
            mlir::Value destination = at(error, result->offsets[failure][0]);
            const mlir::Value origin = at(value, shape->offsets[failure][0]);
            if (node.wrapper != tp::NO_LOCAL)
            {
                const std::optional<Variants> wrapped = variants(result->payload[failure][0]);
                store(integer(builder.getIntegerType(static_cast<unsigned>(wrapped->tagBytes * 8)), node.wrapper),
                    destination);
                destination = at(destination, wrapped->offsets[node.wrapper][0]);
            }
            copyBytes(destination, origin, layout(shape->payload[failure][0]).size);
        }
        leave(error, node.cleanup);
    });
    if (isVoid(node.type))
    {
        return std::nullopt;
    }
    return loadValue(at(value, shape->offsets[success][0]), node.type, node.offset);
}

}
