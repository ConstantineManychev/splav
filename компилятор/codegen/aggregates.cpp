#include "codegen/emission.hpp"

#include "dialect/splav_ops.hpp"

namespace splav::codegen
{

namespace
{

namespace arith = mlir::arith;

}

mlir::Value Emitter::fieldAddress(mlir::Value base, const TypePtr& type, uint32_t index, uint32_t offset)
{
    if (type && type->kind == TypeKind::Vector && index < itemCount(type))
    {
        return at(base, index * stride(type->inner));
    }
    const tp::TypeEntry* info = entry(type);
    if (info == nullptr || info->enumeration || info->columns || index >= info->fields.size())
    {
        report(offset, "поле `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return base;
    }
    return dialect::FieldAddressOp::create(builder, location, pointerType(), base,
        builder.getI64IntegerAttr(static_cast<int64_t>(info->fields[index].offset)),
        builder.getStringAttr(info->fields[index].name));
}

mlir::Value Emitter::structure(const tp::Node& node)
{
    const tp::TypeEntry* info = entry(node.type);
    const mlir::Value result = allocate(node.type, node.offset);
    if (info == nullptr)
    {
        return result;
    }
    for (const tp::Node& field : node.children)
    {
        if (field.op != tp::Op::Label || field.index >= info->fields.size())
        {
            return unsupported(field, "поле литерала пока не поддерживается бэкендом");
        }
        const TypePtr& type = info->fields[field.index].type;
        const mlir::Value value = required(field.children.front());
        if (!isVoid(type) && !terminated())
        {
            storeValue(fieldAddress(result, node.type, field.index, field.offset), value, type);
        }
    }
    return result;
}

mlir::Value Emitter::tuple(const tp::Node& node)
{
    const mlir::Value result = allocate(node.type, node.offset);
    const std::vector<uint64_t> offsets = tupleOffsets(node.type);
    for (size_t index = 0; index < node.children.size() && index < offsets.size(); ++index)
    {
        const TypePtr& type = node.type->arguments[index];
        const mlir::Value value = required(node.children[index]);
        if (!isVoid(type) && !terminated())
        {
            storeValue(at(result, offsets[index]), value, type);
        }
    }
    return result;
}

mlir::Value Emitter::array(const tp::Node& node)
{
    const mlir::Value result = allocate(node.type, node.offset);
    const TypePtr& element = node.type->inner;
    for (size_t index = 0; index < node.children.size(); ++index)
    {
        const mlir::Value value = required(node.children[index]);
        if (!terminated())
        {
            storeValue(at(result, index * stride(element)), value, element);
        }
    }
    return result;
}

mlir::Value Emitter::vector(const tp::Node& node)
{
    const mlir::Value result = allocate(node.type, node.offset);
    const TypePtr& element = node.type->inner;
    for (size_t index = 0; index < node.children.size(); ++index)
    {
        const mlir::Value value = required(node.children[index]);
        if (!terminated())
        {
            store(value, at(result, index * stride(element)));
        }
    }
    return result;
}

mlir::Value Emitter::variant(const tp::Node& node)
{
    std::vector<mlir::Value> payload;
    for (const tp::Node& child : node.children)
    {
        payload.push_back(required(child));
    }
    return makeVariant(node.type, node.index, payload, node.offset);
}

mlir::Value Emitter::makeVariant(
    const TypePtr& type, uint32_t index, const std::vector<mlir::Value>& payload, uint32_t offset)
{
    if (niche(type))
    {
        return index == 0 || payload.empty() ? null() : payload.front();
    }
    const std::optional<Variants> shape = variants(type);
    const mlir::Value result = allocate(type, offset);
    if (!shape || index >= shape->payload.size())
    {
        report(offset, "вариант `" + tp::typeName(type) + "` пока не поддерживается бэкендом");
        return result;
    }
    zeroBytes(result, layout(type).size);
    if (!shape->niche)
    {
        store(integer(builder.getIntegerType(static_cast<unsigned>(shape->tagBytes * 8)), index), result);
    }
    for (size_t item = 0; item < payload.size() && item < shape->payload[index].size(); ++item)
    {
        const TypePtr& stored = shape->payload[index][item];
        if (!isVoid(stored))
        {
            storeValue(at(result, shape->offsets[index][item]), payload[item], stored);
        }
    }
    return result;
}

Sequence Emitter::sequence(const tp::Node& base)
{
    const mlir::Value source = address(base);
    if (base.type->kind == TypeKind::Array)
    {
        return Sequence{source, word(itemCount(base.type))};
    }
    const mlir::Value count = lengthOf(source);
    return Sequence{dataOf(source), count};
}

mlir::Value Emitter::elementAddress(const tp::Node& node)
{
    const tp::Node& base = node.children[0];
    if (!isSequence(base.type))
    {
        return unsupported(node, "индекс этого типа пока не поддерживается бэкендом");
    }
    const auto [data, count] = sequence(base);
    const mlir::Value index = widened(required(node.children[1]), false, 64);
    return dialect::ElementAddressOp::create(builder, location, pointerType(), data, index, count,
        builder.getI64IntegerAttr(static_cast<int64_t>(stride(base.type->inner))), placeAttribute(node));
}

mlir::Value Emitter::slice(const tp::Node& node)
{
    const tp::Node& base = node.children[0];
    if (!isSequence(base.type))
    {
        return unsupported(node, "срез этого типа пока не поддерживается бэкендом");
    }
    const auto [data, count] = sequence(base);
    size_t next = 1;
    const mlir::Value from = node.lowerBound ? widened(required(node.children[next++]), false, 64) : word(0);
    mlir::Value to = count;
    if (node.upperBound)
    {
        to = widened(required(node.children[next]), false, 64);
        if (node.inclusive)
        {
            to = arith::AddIOp::create(builder, location, to, word(1));
        }
    }
    dialect::SliceBoundsOp::create(builder, location, from, to, count, placeAttribute(node));
    const mlir::Value skipped = arith::MulIOp::create(builder, location, from, word(stride(base.type->inner)));
    const mlir::Value remaining = arith::SubIOp::create(builder, location, to, from);
    return fatPointer(at(data, skipped), remaining);
}

mlir::Value Emitter::split(const tp::Node& node)
{
    const tp::Node& base = node.children[0];
    if (node.children.size() != 2 || !isSequence(base.type) || !node.type || node.type->kind != TypeKind::Tuple)
    {
        return unsupported(node, "`разделить` этого значения пока не поддерживается бэкендом");
    }
    const auto [data, count] = sequence(base);
    const mlir::Value middle = widened(required(node.children[1]), false, 64);
    const mlir::Value beyond = arith::CmpIOp::create(builder, location, arith::CmpIPredicate::ugt, middle, count);
    when(beyond, [&] { callRuntime("splav_rt_panic_split", {middle, count, text(place(node))}); });
    const std::vector<uint64_t> offsets = tupleOffsets(node.type);
    const mlir::Value result = allocate(node.type, node.offset);
    const mlir::Value skipped = arith::MulIOp::create(builder, location, middle, word(stride(base.type->inner)));
    const mlir::Value remaining = arith::SubIOp::create(builder, location, count, middle);
    storeValue(at(result, offsets[0]), fatPointer(data, middle), node.type->arguments[0]);
    storeValue(at(result, offsets[1]), fatPointer(at(data, skipped), remaining), node.type->arguments[1]);
    return result;
}

std::optional<mlir::Value> Emitter::length(const tp::Node& node)
{
    const tp::Node& source = node.children.front();
    const TypePtr type = source.type;
    const mlir::Value value = address(source);
    if (type && type->kind == TypeKind::Array)
    {
        return word(itemCount(type));
    }
    if (type && (type->kind == TypeKind::Slice || type->kind == TypeKind::Str))
    {
        return lengthOf(value);
    }
    return unsupported(node, "длина этого типа пока не поддерживается бэкендом");
}

mlir::Value Emitter::membership(const tp::Node& node)
{
    if (node.children.size() != 2 || !node.children.front().type)
    {
        return unsupported(node, "`в` пока не поддерживается бэкендом");
    }
    const TypePtr type = node.children.front().type;
    const tp::Node& collection = node.children[1];
    const mlir::Value value = required(node.children.front());
    if (collection.op == tp::Op::Range && collection.children.size() == 2 && scalarType(type))
    {
        const mlir::Value lowest = required(collection.children[0]);
        const mlir::Value highest = required(collection.children[1]);
        const mlir::Value above = compareScalars(tp::Operator::GreaterEqual, type, value, lowest);
        const mlir::Value below =
            compareScalars(collection.inclusive ? tp::Operator::LessEqual : tp::Operator::Less, type, value, highest);
        return arith::AndIOp::create(builder, location, above, below);
    }
    if (!isSequence(collection.type))
    {
        return unsupported(node, "`в` для этого значения пока не поддерживается бэкендом");
    }
    const TypePtr element = collection.type->inner;
    const auto [data, count] = sequence(collection);
    const mlir::Value found = allocateScalar(builder.getI1Type());
    store(truth(false), found);
    countedLoop({}, word(0), count, builtinType("разм"), false, [&](mlir::Value index)
    {
        const mlir::Value bytes = arith::MulIOp::create(builder, location, index, word(stride(element)));
        mlir::Value item = at(data, bytes);
        if (!isAggregate(element))
        {
            item = load(requiredType(element, node.offset), item);
        }
        const mlir::Value equal = equalValues(item, value, element, node.offset);
        when(equal, [&] { store(truth(true), found); });
    });
    return load(builder.getI1Type(), found);
}

}
