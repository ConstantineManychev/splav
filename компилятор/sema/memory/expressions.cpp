#include "sema/memory/body.hpp"
#include "sema/memory/solver.hpp"

#include "sema/naming.hpp"

#include <algorithm>

namespace splav::memory
{

namespace
{

constexpr std::string_view PRELUDE = "ядро.прелюдия";
constexpr std::string_view MEMORY = "ядро.память";
constexpr std::string_view CHANNEL = "ядро.канал";

bool selfForm(const std::string& form)
{
    return form == "сам" || form == "&сам" || form == "&изм сам";
}

TypePtr stripReferences(TypePtr type)
{
    while (type && type->kind == TypeKind::Reference)
    {
        type = type->target;
    }
    return type;
}

bool portable(const TypePtr& type, int depth = 0)
{
    if (depth > 8 || !linear(type) || type->kind == TypeKind::RegValue)
    {
        return true;
    }
    if (type->kind == TypeKind::Composite)
    {
        const TypeDecl* decl = type->decl;
        if (decl->name == "Общий" && decl->unit->name == MEMORY)
        {
            return true;
        }
        if (decl->linearExplicit)
        {
            return false;
        }
        for (const auto& [name, field] : decl->fields)
        {
            const TypePtr part = fieldOf(type, name);
            if (part && !portable(part, depth + 1))
            {
                return false;
            }
        }
        for (const auto& [name, fields] : decl->variants)
        {
            if (const std::optional<VariantFields> variant = variantOf(type, name))
            {
                for (const auto& [label, part] : *variant)
                {
                    if (part && !portable(part, depth + 1))
                    {
                        return false;
                    }
                }
            }
        }
        return true;
    }
    if (type->kind == TypeKind::Tuple)
    {
        for (const TypePtr& item : type->items)
        {
            if (!portable(item, depth + 1))
            {
                return false;
            }
        }
        return true;
    }
    if (type->kind == TypeKind::Optional)
    {
        return portable(type->target, depth + 1);
    }
    return false;
}

std::vector<Region*> since(const std::vector<Region*>& borrows, size_t from)
{
    return std::vector<Region*>(borrows.begin() + static_cast<std::ptrdiff_t>(from), borrows.end());
}

}

Value Analysis::evaluate(const Node* node, TypePtr expected, const std::string& mode, bool mutableAccess)
{
    try
    {
        return evaluateInner(node, expected, mode, mutableAccess);
    }
    catch (const Unsupported& reason)
    {
        note(node, reason.reason);
        return make(unknownType(reason.reason), node, currentNumber());
    }
}

Value Analysis::evaluateInner(const Node* node, const TypePtr& expected, const std::string& mode, bool mutableAccess)
{
    switch (node->kind)
    {
    case Kind::Literal:
        return literal(node, expected);
    case Kind::Paren:
        return evaluate(node->value, expected, mode, mutableAccess);
    case Kind::Name:
        return name(node, expected, mode, mutableAccess);
    case Kind::Member:
        return member(node, expected, mode, mutableAccess);
    case Kind::Index:
        return index(node, expected, mode, mutableAccess);
    case Kind::Call:
        return call(node, expected, mode);
    case Kind::Reference:
        return reference(node, expected);
    case Kind::Prefix:
        return prefix(node, expected, mode);
    case Kind::Binary:
        return binary(node, expected);
    case Kind::Comparison:
    case Kind::Membership:
    case Kind::Logical:
    case Kind::Not:
        return logic(node);
    case Kind::Is:
    {
        const Value value = evaluateForMatch(node->value);
        Point* at = point(PointKind::Check, siteOf(node));
        hold(value, at->number);
        return make(boolType(), node, at->number);
    }
    case Kind::Cast:
    {
        const Value value = evaluate(node->value);
        Point* at = point(PointKind::Use, siteOf(node));
        hold(value, at->number);
        return make(resolveType(node->type, "как"), node, at->number);
    }
    case Kind::Range:
    {
        TypePtr bound = unknownType("граница");
        for (const Node* edge : {node->from, node->to})
        {
            if (edge != nullptr)
            {
                bound = evaluate(edge).type;
            }
        }
        const TypeDecl* range = *program.prelude->types.find(nameKey("Диапазон"));
        return make(compositeType(range, {bound}, {}), node, currentNumber());
    }
    case Kind::CompoundLiteral:
        return compoundLiteral(node, expected);
    case Kind::Tuple:
    {
        std::vector<Value> values;
        const size_t hung = pending.size();
        for (size_t index = 0; index < node->items.size(); ++index)
        {
            TypePtr wanted;
            if (expected && expected->kind == TypeKind::Tuple && index < expected->items.size())
            {
                wanted = expected->items[index];
            }
            if (expected && expected->kind == TypeKind::Tuple && index >= expected->items.size())
            {
                break;
            }
            values.push_back(evaluate(node->items[index], wanted));
            hang(values.back(), node->items[index], say("кортежа", "tuple"));
        }
        pending.resize(hung);
        Point* at = point(PointKind::Use, siteOf(node));
        std::vector<TypePtr> types;
        bool tracked = false;
        for (const Value& value : values)
        {
            hold(value, at->number);
            types.push_back(value.type);
            tracked = tracked || value.tracked;
        }
        Value result = make(tupleType(std::move(types)), node, at->number);
        result.tracked = tracked;
        return result;
    }
    case Kind::Match:
        return match(node, expected, mode);
    case Kind::Closure:
        return closure(node, expected);
    case Kind::Together:
        return together(node, expected);
    case Kind::Placeholder:
        return make(unknownType("_"), node, currentNumber());
    case Kind::ArrayType:
    case Kind::SliceType:
    case Kind::OptionalType:
    case Kind::DynType:
    case Kind::RawPointer:
    case Kind::FunctionType:
    case Kind::StructType:
    case Kind::EnumType:
    case Kind::SetType:
        return make(typeValue(resolveType(node, "тип")), node, currentNumber());
    case Kind::Asm:
        for (const Labeled& operand : node->labeled)
        {
            evaluate(operand.value);
        }
        return make(voidType(), node, currentNumber());
    default:
        throw Unsupported{"выражение " + kindText(node->kind)};
    }
}

Value Analysis::literal(const Node* node, const TypePtr& expected)
{
    switch (node->literal)
    {
    case LiteralKind::String:
        return make(stringType(program.regions.staticRegion()), node, currentNumber());
    case LiteralKind::Bool:
        return make(boolType(), node, currentNumber());
    case LiteralKind::Char:
        return make(charType(), node, currentNumber());
    case LiteralKind::Byte:
        return make(byteType(), node, currentNumber());
    default:
        if (expected && expected->kind == TypeKind::Simple)
        {
            return make(expected, node, currentNumber());
        }
        return make(simpleType(node->literal == LiteralKind::Integer ? "ц64" : "в64"), node, currentNumber());
    }
}

Value Analysis::name(const Node* node, const TypePtr& expected, const std::string& mode, bool mutableAccess)
{
    if (findBinding(*node->name) != nullptr)
    {
        PlacePtr found = place(node);
        if (mode == "перебор")
        {
            return iterationSource(found, node, mutableAccess);
        }
        return read(found, node, mode == "значение" || mode == "запуск" ? "значение" : "чтение");
    }
    return globalValue(*node->name, node, expected, unit);
}

Value Analysis::globalValue(const std::string& name, const Node* node, const TypePtr& expected, Unit* module)
{
    const std::string key = nameKey(name);
    if (Constant** constant = module->constants.find(key))
    {
        return constantValue(**constant, node);
    }
    if (FunctionDecl** callee = module->functions.find(key))
    {
        return make(callableType({*callee}, nullptr), node, currentNumber());
    }
    TypeDecl** decl = module->types.find(key);
    if (decl == nullptr && module == unit)
    {
        decl = program.prelude->types.find(key);
    }
    if (decl != nullptr)
    {
        const TypePtr instance = program.instance(*decl, {}, TypeScope{module, {}, nullptr},
            [this](const std::string&, const std::optional<std::string>&, Site site)
        { return program.regions.variable("тип", std::move(site)); }, false);
        return make(typeValue(instance), node, currentNumber());
    }
    if (module == unit)
    {
        if (Unit** imported = module->imports.find(key))
        {
            return make(moduleValue(*imported), node, currentNumber());
        }
        if (const auto found = typeArguments.find(key); found != typeArguments.end())
        {
            return make(typeValue(found->second), node, currentNumber());
        }
        if (isSimpleName(name) || name == "стр" || name == "Вектор")
        {
            if (name == "Вектор")
            {
                return make(typeValue(simpleType("вектор")), node, currentNumber());
            }
            if (name == "стр")
            {
                return make(
                    typeValue(stringType(program.regions.variable("тип", siteOf(node)))), node, currentNumber());
            }
            return make(typeValue(simpleType(name)), node, currentNumber());
        }
    }
    if (const TypePtr variant = findVariant(name, expected, module))
    {
        return variantValue(variant, name, {}, node);
    }
    throw Unsupported{"неизвестное имя " + name};
}

Value Analysis::constantValue(Constant& constant, const Node* node)
{
    if (const TypePtr alias = program.constantAsType(constant))
    {
        const TypePtr fresh =
            program.freshenAlias(alias, [this](const std::string&, const std::optional<std::string>&, Site site)
        { return program.regions.variable("тип", std::move(site)); }, siteOf(node));
        return make(typeValue(fresh), node, currentNumber());
    }
    if (!constant.type)
    {
        if (constant.node->type != nullptr)
        {
            Region* staticRegion = program.regions.staticRegion();
            constant.type = program.resolveType(constant.node->type, TypeScope{constant.unit, {}, nullptr},
                [staticRegion](const std::string&, const std::optional<std::string>&, Site) { return staticRegion; });
        }
        else
        {
            constant.type = constantType(constant);
        }
    }
    return make(constant.type, node, currentNumber());
}

TypePtr Analysis::constantType(Constant& constant)
{
    const Node* value = constant.node->value;
    if (value->kind == Kind::Literal)
    {
        if (value->literal == LiteralKind::String)
        {
            return stringType(program.regions.staticRegion());
        }
        return simpleType("число");
    }
    if (value->kind == Kind::Call && value->function->kind == Kind::Member)
    {
        const Node* object = value->function->object;
        if (object->kind == Kind::Name)
        {
            if (Unit** target = constant.unit->imports.find(nameKey(*object->name)))
            {
                if (FunctionDecl** callee = (*target)->functions.find(nameKey(*value->function->name)))
                {
                    program.header(**callee);
                    return (*callee)->result;
                }
            }
        }
    }
    if (value->kind == Kind::CompoundLiteral && value->type != nullptr)
    {
        Region* staticRegion = program.regions.staticRegion();
        try
        {
            return program.resolveType(value->type, TypeScope{constant.unit, {}, nullptr},
                [staticRegion](const std::string&, const std::optional<std::string>&, Site) { return staticRegion; });
        }
        catch (const ProgramError&)
        {
            return simpleType("константа");
        }
    }
    return simpleType("константа");
}

TypePtr Analysis::findVariant(const std::string& name, const TypePtr& expected, Unit* module)
{
    const std::string key = nameKey(name);
    const bool optional = key == nameKey("Есть") || key == nameKey("Ничего");
    if (expected && expected->kind == TypeKind::Optional && optional)
    {
        return expected;
    }
    if (expected && expected->kind == TypeKind::Composite && expected->decl->variants.contains(key))
    {
        return expected;
    }
    if (optional)
    {
        return optionalType(unknownType("опц"));
    }
    if (key == nameKey("Успех") || key == nameKey("Ошибка"))
    {
        const TypeDecl* result = *program.prelude->types.find(nameKey("Итог"));
        if (expected && expected->kind == TypeKind::Composite && expected->decl == result)
        {
            return expected;
        }
        return compositeType(result, {unknownType("т"), unknownType("о")}, {});
    }
    std::vector<TypeDecl*> candidates;
    std::vector<Unit*> sources{module};
    for (const auto& [alias, imported] : module->imports)
    {
        sources.push_back(imported);
    }
    for (Unit* origin : sources)
    {
        for (const auto& [typeName, decl] : origin->types)
        {
            if (decl->kind == "переч" && decl->variants.contains(key))
            {
                candidates.push_back(decl);
            }
        }
    }
    if (expected && expected->kind == TypeKind::Composite)
    {
        for (TypeDecl* candidate : candidates)
        {
            if (candidate == expected->decl)
            {
                return expected;
            }
        }
        for (const TypePtr& field : resultFields(expected))
        {
            if (field->kind == TypeKind::Composite && field->decl->variants.contains(key))
            {
                return field;
            }
        }
    }
    if (!candidates.empty())
    {
        TypeDecl* decl = candidates.front();
        return program.instance(decl, {}, TypeScope{decl->unit, {}, nullptr},
            [this](const std::string&, const std::optional<std::string>&, Site site)
        { return program.regions.variable("вариант", std::move(site)); }, false);
    }
    return nullptr;
}

std::vector<TypePtr> Analysis::resultFields(const TypePtr& type)
{
    if (type->kind == TypeKind::Composite && type->decl->name == "Итог")
    {
        return type->items;
    }
    return {};
}

Value Analysis::variantValue(
    const TypePtr& type, const std::string& name, const std::vector<const Node*>& arguments, const Node* node)
{
    if (type->kind == TypeKind::Optional)
    {
        if (nameKey(name) == nameKey("Ничего"))
        {
            return make(type, node, currentNumber());
        }
        if (!arguments.empty())
        {
            const bool unknown = type->target->kind == TypeKind::Unknown;
            const Value value = evaluate(arguments.front(), unknown ? nullptr : type->target);
            const TypePtr result = optionalType(fresh(unknown ? value.type : type->target, siteOf(node), "есть"));
            subtype(value.type, result->target, siteOf(arguments.front()));
            Point* at = point(PointKind::Use, siteOf(node));
            hold(value, at->number);
            Value made = make(result, node, at->number);
            made.tracked = value.tracked;
            return made;
        }
        return make(type, node, currentNumber());
    }
    if (type->kind == TypeKind::Composite)
    {
        const bool partial = std::any_of(type->items.begin(), type->items.end(),
            [](const TypePtr& item) { return item->kind == TypeKind::Unknown; });
        if (type->decl->name == "Итог" && partial)
        {
            std::vector<Value> values;
            for (const Node* argument : arguments)
            {
                values.push_back(evaluate(argument));
            }
            std::vector<TypePtr> types = type->items;
            const size_t position = nameKey(name) == nameKey("Успех") ? 0 : 1;
            if (!values.empty())
            {
                types[position] = fresh(values.front().type, siteOf(node), "итог");
                subtype(values.front().type, types[position], siteOf(arguments.front()));
            }
            else if (position == 0)
            {
                types[0] = voidType();
            }
            Point* at = point(PointKind::Use, siteOf(node));
            bool tracked = false;
            for (const Value& value : values)
            {
                hold(value, at->number);
                tracked = tracked || value.tracked;
            }
            Value made = make(compositeType(type->decl, types, {}), node, at->number);
            made.tracked = tracked;
            return made;
        }
        const TypePtr created = fresh(type, siteOf(node), "вариант");
        ordinaryObject(created, node);
        const VariantFields fields = variantOf(created, name).value_or(VariantFields{});
        std::vector<Value> values;
        const size_t hung = pending.size();
        for (size_t index = 0; index < arguments.size(); ++index)
        {
            const TypePtr wanted = index < fields.size() ? fields[index].second : nullptr;
            const Value value = evaluate(arguments[index], wanted);
            values.push_back(value);
            hang(value, arguments[index], say("варианта `", "variant `") + name + "`");
            if (wanted)
            {
                ConstraintData data;
                data.present = true;
                subtype(value.type, wanted, siteOf(arguments[index]), "поле", data);
            }
        }
        pending.resize(hung);
        Point* at = point(PointKind::Use, siteOf(node));
        bool tracked = false;
        for (const Value& value : values)
        {
            hold(value, at->number);
            tracked = tracked || value.tracked;
        }
        Value made = make(created, node, at->number);
        made.tracked = tracked;
        return made;
    }
    throw Unsupported{"вариант " + name};
}

Value Analysis::iterationSource(PlacePtr origin, const Node* node, bool mutableAccess)
{
    const TypePtr type = origin->type;
    if (type->kind == TypeKind::Array)
    {
        return borrow(origin, mutableAccess, node, true);
    }
    if (type->kind == TypeKind::Slice)
    {
        return read(origin, node, "чтение");
    }
    if (type->kind == TypeKind::Reference)
    {
        const TypePtr target = type->target;
        if (target->kind == TypeKind::Slice || target->kind == TypeKind::Array)
        {
            const Value value = read(origin, node, "чтение");
            Value result =
                make(sliceType(type->mutableAccess && mutableAccess, type->region, target->target), node, value.start);
            result.tracked = value.tracked;
            return result;
        }
        if (target->kind == TypeKind::Composite && target->decl->methods.contains(nameKey("итер")))
        {
            return callMethod(origin, "итер", {}, node, nullptr);
        }
    }
    if (type->kind == TypeKind::Composite)
    {
        if (type->decl->methods.contains(nameKey("след")))
        {
            return read(origin, node, "значение");
        }
        if (type->decl->methods.contains(nameKey("итер")))
        {
            return callMethod(origin, "итер", {}, node, nullptr);
        }
    }
    return read(origin, node, "чтение");
}

Value Analysis::member(const Node* node, const TypePtr& expected, const std::string& mode, bool mutableAccess)
{
    const Node* object = node->object;
    if (object->kind == Kind::Name && findBinding(*object->name) == nullptr)
    {
        const std::string key = nameKey(*object->name);
        if (Unit** target = unit->imports.find(key))
        {
            return moduleMember(*target, *node->name, node, expected);
        }
        if (TypeDecl* decl = findType(*object->name))
        {
            const TypePtr instance = program.instance(decl, {}, TypeScope{decl->unit, {}, nullptr},
                [this](const std::string&, const std::optional<std::string>&, Site site)
            { return program.regions.variable("тип", std::move(site)); }, false);
            return typeMember(instance, *node->name, node, expected);
        }
        if (Constant** constant = unit->constants.find(key))
        {
            if (const TypePtr alias = program.constantAsType(**constant))
            {
                return typeMember(alias, *node->name, node, expected);
            }
        }
        if (isSimpleName(*object->name) || *object->name == "стр")
        {
            const TypePtr builtin =
                *object->name == "стр" ? stringType(program.regions.staticRegion()) : simpleType(*object->name);
            return typeMember(builtin, *node->name, node, expected);
        }
    }
    if (pathNotValue(object))
    {
        const Value base = evaluate(object);
        if (base.type->kind == TypeKind::ModuleValue)
        {
            return moduleMember(base.type->unit, *node->name, node, expected);
        }
        if (base.type->kind == TypeKind::TypeValue)
        {
            return typeMember(base.type->target, *node->name, node, expected);
        }
    }
    PlacePtr found = place(node);
    if (!found)
    {
        return make(unknownType("поле"), node, currentNumber());
    }
    if (mode == "перебор")
    {
        return iterationSource(found, node, mutableAccess);
    }
    return read(found, node, mode == "значение" || mode == "запуск" ? "значение" : "чтение");
}

Value Analysis::moduleMember(Unit* module, const std::string& name, const Node* node, const TypePtr&)
{
    const std::string key = nameKey(name);
    if (FunctionDecl** callee = module->functions.find(key))
    {
        return make(callableType({*callee}, nullptr), node, currentNumber());
    }
    if (Constant** constant = module->constants.find(key))
    {
        return constantValue(**constant, node);
    }
    if (TypeDecl** decl = module->types.find(key))
    {
        const TypePtr instance = program.instance(*decl, {}, TypeScope{module, {}, nullptr},
            [this](const std::string&, const std::optional<std::string>&, Site site)
        { return program.regions.variable("тип", std::move(site)); }, false);
        return make(typeValue(instance), node, currentNumber());
    }
    if (Unit** imported = module->imports.find(key))
    {
        return make(moduleValue(*imported), node, currentNumber());
    }
    throw Unsupported{"нет " + name + " в " + module->name};
}

Value Analysis::typeMember(const TypePtr& type, const std::string& name, const Node* node, const TypePtr&)
{
    const std::string key = nameKey(name);
    if (type->kind == TypeKind::Composite)
    {
        if (FunctionDecl* const* method = type->decl->methods.find(key))
        {
            return make(callableType({*method}, type), node, currentNumber());
        }
        if (type->decl->variants.contains(key))
        {
            return variantValue(type, name, {}, node);
        }
    }
    if (type->kind == TypeKind::Simple || (type->kind == TypeKind::Slice && type->string))
    {
        if (Ordered<FunctionDecl*>* methods = program.methodsOf(type))
        {
            if (FunctionDecl** method = methods->find(key))
            {
                return make(callableType({*method}, type), node, currentNumber());
            }
        }
    }
    throw Unsupported{"нет " + name + " у типа " + show(type)};
}

Value Analysis::index(const Node* node, const TypePtr& expected, const std::string& mode, bool)
{
    if (node->index->kind == Kind::Range)
    {
        return slice(node, expected);
    }
    PlacePtr found = place(node);
    if (!found)
    {
        return make(unknownType("индекс"), node, currentNumber());
    }
    return read(found, node, mode == "значение" || mode == "запуск" ? "значение" : "чтение");
}

Value Analysis::slice(const Node* node, const TypePtr& expected)
{
    const Node* range = node->index;
    for (const Node* edge : {range->from, range->to})
    {
        if (edge != nullptr)
        {
            evaluate(edge);
        }
    }
    if (pathNotValue(node->object))
    {
        throw Unsupported{"срез типа"};
    }
    PlacePtr base = place(node->object);
    if (!base)
    {
        return make(unknownType("срез"), node, currentNumber());
    }
    base = dereference(base, node->object);
    const TypePtr type = base->type;
    bool mutableAccess = false;
    if (expected && expected->kind == TypeKind::Slice)
    {
        mutableAccess = expected->mutableAccess;
    }
    else
    {
        mutableAccess = base->writable && !base->readOnly && !(type->kind == TypeKind::Slice && !type->mutableAccess);
    }
    if (type->kind == TypeKind::Array)
    {
        return borrow(base, mutableAccess, node, true);
    }
    if (type->kind == TypeKind::Slice)
    {
        const Value value = read(base, node->object, "чтение");
        if (mutableAccess && !type->mutableAccess)
        {
            if (expected && expected->kind == TypeKind::Slice && expected->mutableAccess)
            {
                error(siteOf(node), 406,
                    say("изменяемый срез из среза для чтения", "mutable slice of a read-only slice"));
            }
            mutableAccess = false;
        }
        Value result = make(sliceType(mutableAccess, type->region, type->target, type->string), node, value.start);
        result.tracked = value.tracked;
        return result;
    }
    throw Unsupported{"срез " + show(type)};
}

Value Analysis::reference(const Node* node, const TypePtr&)
{
    const Node* operand = node->operand;
    if (pathNotValue(operand)
        && (operand->kind == Kind::Name || operand->kind == Kind::Member || operand->kind == Kind::Call))
    {
        const Value value = evaluate(operand);
        if (value.type->kind == TypeKind::TypeValue)
        {
            return make(typeValue(referenceType(
                            node->mutableAccess, program.regions.variable("тип", siteOf(node)), value.type->target)),
                node, value.start);
        }
    }
    PlacePtr found = place(operand);
    if (!found)
    {
        return make(unknownType("ссылка"), node, currentNumber());
    }
    return borrow(found, node->mutableAccess, node);
}

Value Analysis::borrow(PlacePtr target, bool mutableAccess, const Node* node, bool slice)
{
    if (mutableAccess)
    {
        checkWrite(*target, node);
        breakCapsule(target, node, say("занято через `&изм` вне `через`", "is borrowed with `&изм` outside `через`"));
    }
    if (target->root != nullptr && target->root->capture != nullptr)
    {
        markCapture(target->root, mutableAccess ? "запись" : "чтение");
    }
    const TypePtr targetType = target->type;
    const auto build = [&](Region* region)
    {
        if (slice && targetType->kind == TypeKind::Array)
        {
            return sliceType(mutableAccess, region, targetType->target);
        }
        return referenceType(mutableAccess, region, targetType);
    };
    if (target->tracked && target->root != nullptr)
    {
        Region* loan = program.regions.make(RegionKind::Borrow, target->description(), siteOf(node));
        loan->place = target;
        loan->mutableBorrow = mutableAccess;
        PointData data;
        data.borrow = loan;
        data.place = target;
        Point* at = point(PointKind::Borrow, siteOf(node), data);
        loan->point = at->number;
        borrows.push_back(loan);
        for (Region* region : target->pathRegions)
        {
            constrain(region, loan, siteOf(node), "перезаём");
        }
        Value value = make(build(loan), node, at->number);
        value.tracked = true;
        return value;
    }
    Region* region = target->region != nullptr ? target->region : program.regions.variable("место", siteOf(node));
    Point* at = nullptr;
    if (target->root != nullptr)
    {
        PointData data;
        data.place = target;
        at = point(PointKind::Read, siteOf(node), data);
    }
    else
    {
        at = point(PointKind::Use, siteOf(node));
    }
    return make(build(region), node, at->number);
}

Value Analysis::prefix(const Node* node, const TypePtr& expected, const std::string& mode)
{
    const std::string& op = node->op;
    if (op == "попытка")
    {
        return attempt(node, expected);
    }
    if (op == "*")
    {
        PlacePtr found = place(node);
        if (!found)
        {
            return make(unknownType("*"), node, currentNumber());
        }
        return read(found, node, mode == "значение" ? "значение" : "чтение");
    }
    if (op == "опасно" || op == "компил")
    {
        return evaluate(node->operand, expected, mode);
    }
    const Value value = evaluate(node->operand, expected);
    Point* at = point(PointKind::Use, siteOf(node));
    hold(value, at->number);
    return make(value.type->kind == TypeKind::Simple ? value.type : simpleType("число"), node, at->number);
}

Value Analysis::attempt(const Node* node, const TypePtr&)
{
    const Value value = evaluate(node->operand);
    const TypePtr type = value.type;
    TypePtr success = unknownType("попытка");
    if (type->kind == TypeKind::Composite && type->decl->name == "Итог")
    {
        success = type->items.front();
    }
    else if (type->kind == TypeKind::Optional)
    {
        success = type->target;
    }
    Point* branching = point(PointKind::Check, siteOf(node));
    hold(value, branching->number);
    abandonPending(node, "попытка");
    PointData data;
    data.form = "попытка";
    data.anchor = "попытка";
    point(PointKind::Exit, siteOf(node), data);
    exitTo(scopes.front(), siteOf(node), "попытка");
    functionExits.push_back(current);
    current = branching;
    Point* at = point(PointKind::Branch, siteOf(node));
    Value result = make(success, node, at->number);
    if (linear(success))
    {
        result.place = value.place;
    }
    result.tracked = value.tracked;
    result.readOnly = value.readOnly;
    return result;
}

Value Analysis::binary(const Node* node, const TypePtr& expected)
{
    const Value left =
        evaluate(node->left, expected && expected->kind == TypeKind::Simple ? expected : nullptr, "чтение");
    const Value right = evaluate(node->right, left.type->kind == TypeKind::Simple ? left.type : nullptr, "чтение");
    Point* at = point(PointKind::Use, siteOf(node));
    hold(left, at->number);
    hold(right, at->number);
    if (left.type->kind == TypeKind::Composite)
    {
        std::string method;
        if (node->op == "+")
        {
            method = "сложить";
        }
        else if (node->op == "-")
        {
            method = "вычесть";
        }
        else if (node->op == "*")
        {
            method = "умножить";
        }
        if (!method.empty())
        {
            if (FunctionDecl* const* callee = left.type->decl->methods.find(nameKey(method)))
            {
                program.header(**callee);
                return make((*callee)->result, node, at->number);
            }
        }
    }
    if (node->op == "+?" || node->op == "-?" || node->op == "*?")
    {
        const TypePtr type = left.type->kind == TypeKind::Optional ? left.type->target : left.type;
        return make(optionalType(type), node, at->number);
    }
    TypePtr type = left.type->kind == TypeKind::Simple && left.type->name != "число" ? left.type : right.type;
    if (type->kind != TypeKind::Simple)
    {
        type = simpleType("число");
    }
    return make(type, node, at->number);
}

Value Analysis::logic(const Node* node)
{
    if (node->kind == Kind::Not)
    {
        const Value value = evaluate(node->operand, nullptr, "чтение");
        Point* at = point(PointKind::Use, siteOf(node));
        hold(value, at->number);
        return make(boolType(), node, at->number);
    }
    if (node->kind == Kind::Logical)
    {
        auto [yes, no, bound] = condition(node);
        merge({yes, no}, node);
        return make(boolType(), node, currentNumber());
    }
    const Value left = evaluate(node->left, nullptr, "чтение");
    const Value right = evaluate(node->right, left.type->kind == TypeKind::Simple ? left.type : nullptr, "чтение");
    Point* at = point(PointKind::Use, siteOf(node));
    hold(left, at->number);
    hold(right, at->number);
    return make(boolType(), node, at->number);
}

Value Analysis::compoundLiteral(const Node* node, const TypePtr&)
{
    TypePtr type;
    if (node->type != nullptr)
    {
        const Value typed = evaluate(node->type);
        type = typed.type->kind == TypeKind::TypeValue ? typed.type->target : unknownType("литерал");
    }
    if (type && type->kind == TypeKind::Composite)
    {
        TypePtr created = fresh(type, siteOf(node), "литерал");
        ordinaryObject(created, node);
        Region* packing = nullptr;
        if (capsuleRegion(created) != nullptr)
        {
            packing = newCapsule(created->decl->name + "{…}", siteOf(node));
            std::vector<Region*> regions = created->regions;
            regions.front() = packing;
            created = compositeType(created->decl, created->items, regions);
        }
        std::vector<Value> values;
        Region* arenaRegion = nullptr;
        const size_t hung = pending.size();
        for (const Labeled& element : node->labeled)
        {
            std::optional<std::string> fieldName = element.label;
            if (!fieldName && element.value->kind == Kind::Name)
            {
                fieldName = element.value->name;
            }
            const TypePtr fieldType = fieldName ? fieldOf(created, *fieldName) : nullptr;
            const Value value = evaluate(element.value, fieldType);
            values.push_back(value);
            hang(value, element.value, say("литерала `", "literal `") + created->decl->name + "`");
            if (packing != nullptr && fieldName && created->decl->regionField
                && nameKey(*fieldName) == nameKey(*created->decl->regionField)
                && value.type->kind == TypeKind::RegValue)
            {
                Binding* root = value.place ? value.place->root : nullptr;
                arenaRegion = root != nullptr && root->reg != nullptr ? root->reg : nullptr;
                if (arenaRegion == nullptr)
                {
                    arenaRegion = value.type->region;
                }
                continue;
            }
            if (fieldType)
            {
                ConstraintData data;
                data.present = true;
                subtype(value.type, fieldType, siteOf(element.value), "поле", data);
            }
        }
        pending.resize(hung);
        Point* at = point(PointKind::Use, siteOf(node));
        bool tracked = false;
        for (const Value& value : values)
        {
            hold(value, at->number);
            tracked = tracked || value.tracked;
        }
        if (packing != nullptr && arenaRegion != nullptr)
        {
            packing->source = arenaRegion;
            if (arenaRegion->hasEnds)
            {
                PointData data;
                data.region = arenaRegion;
                Point* absorbed = point(PointKind::AbsorbRegion, siteOf(node), data);
                arenaRegion->ends.push_back(absorbed->number);
                at = absorbed;
            }
        }
        Value result = make(created, node, at->number);
        result.tracked = tracked;
        return result;
    }
    const TypePtr element = type && type->kind == TypeKind::Array ? type->target : nullptr;
    std::vector<Value> values;
    const size_t hung = pending.size();
    for (const Labeled& entry : node->labeled)
    {
        values.push_back(evaluate(entry.value, element));
        hang(values.back(), entry.value, say("литерала массива", "array literal"));
    }
    pending.resize(hung);
    Point* at = point(PointKind::Use, siteOf(node));
    for (const Value& value : values)
    {
        hold(value, at->number);
    }
    return make(type ? type : unknownType("литерал"), node, at->number);
}

Value Analysis::match(const Node* node, const TypePtr& expected, const std::string& mode)
{
    const Value scrutinee = evaluateForMatch(node->value);
    Point* branching = point(PointKind::Check, siteOf(node));
    hold(scrutinee, branching->number);
    const auto matching = matchMode(scrutinee);
    std::vector<Point*> ends;
    std::vector<Value> results;
    if (scrutinee.place && linear(scrutinee.type) && scrutinee.type->kind != TypeKind::Reference)
    {
        PointData data;
        data.place = scrutinee.place;
        point(PointKind::Move, siteOf(node->value), data);
        branching = current;
    }
    for (const Node* arm : node->items)
    {
        current = branching;
        point(PointKind::Branch, siteOf(arm));
        enter("ветвь", arm);
        std::vector<std::tuple<std::string, Value, bool>> bound;
        collectBindings(arm->pattern, scrutinee.type, scrutinee, bound, matching);
        for (const auto& [name, value, mutableAccess] : bound)
        {
            bindValue(name, mutableAccess, value, value.node);
        }
        if (arm->guard != nullptr)
        {
            evaluate(arm->guard, nullptr, "чтение");
        }
        const Node* body = arm->body;
        if (body->kind == Kind::Block)
        {
            for (const Node* statement : body->items)
            {
                this->statement(statement);
            }
        }
        else if (body->kind == Kind::Expression)
        {
            const Value value = evaluate(body->value, expected, mode != "инструкция" ? "значение" : "инструкция");
            if (!value.type->simple("никогда"))
            {
                results.push_back(value);
                if (current != nullptr)
                {
                    hold(value, point(PointKind::Use, siteOf(body))->number);
                }
            }
        }
        else
        {
            statement(body);
        }
        if (current != nullptr)
        {
            leaveScope(siteOf(arm->lastToken(source)));
        }
        else
        {
            scopes.pop_back();
        }
        ends.push_back(current);
    }
    merge(ends, node);
    if (results.empty())
    {
        return make(current == nullptr ? neverType() : voidType(), node, currentNumber());
    }
    TypePtr chosen;
    for (const Value& value : results)
    {
        if (value.type->kind != TypeKind::Unknown)
        {
            chosen = value.type;
            break;
        }
    }
    if (!chosen)
    {
        chosen = results.front().type;
    }
    const TypePtr common = fresh(chosen, siteOf(node), "выбор");
    bool tracked = false;
    for (const Value& value : results)
    {
        subtype(value.type, common, siteOf(value.node), "выбор");
        tracked = tracked || value.tracked;
    }
    Value result = make(common, node, currentNumber());
    result.tracked = tracked;
    return result;
}

Value Analysis::together(const Node* node, const TypePtr&)
{
    recordSuspension(SuspensionEntry{SuspensionEntry::Kind::Source, nullptr, node,
        say("`вместе` ждёт свои ветви", "`вместе` waits for its branches"), std::nullopt, {}});
    std::vector<Value> branches;
    std::vector<std::vector<Region*>> groups;
    for (const Node* argument : node->items)
    {
        const size_t before = borrows.size();
        inTogether = true;
        const Value value = evaluate(argument);
        inTogether = false;
        branches.push_back(value);
        groups.push_back(since(borrows, before));
    }
    Point* at = point(PointKind::Together, siteOf(node));
    for (const Value& value : branches)
    {
        hold(value, at->number);
    }
    checkSimultaneity(groups, "ветви");
    if (node->op == "первый")
    {
        TypePtr type;
        for (const Value& value : branches)
        {
            if (value.type->kind == TypeKind::Function && value.type->target)
            {
                const TypePtr candidate = value.type->target;
                if (candidate->kind == TypeKind::Composite && !candidate->items.empty()
                    && candidate->items.front()->simple("никогда"))
                {
                    continue;
                }
                type = candidate;
                break;
            }
        }
        if (!type && !branches.empty() && branches.front().type->kind == TypeKind::Function)
        {
            type = branches.front().type->target;
        }
        return make(type ? type : unknownType("первый"), node, at->number);
    }
    std::vector<TypePtr> successes;
    TypePtr failure;
    for (const Value& value : branches)
    {
        const TypePtr type = value.type;
        if (type->kind == TypeKind::Composite && type->decl->name == "Итог")
        {
            successes.push_back(type->items.front());
            failure = type->items[1];
        }
        else
        {
            successes.push_back(type);
        }
    }
    std::vector<TypePtr> meaningful;
    for (const TypePtr& type : successes)
    {
        if (!type->simple("пусто"))
        {
            meaningful.push_back(type);
        }
    }
    const TypePtr success = meaningful.empty() ? voidType()
        : meaningful.size() == 1               ? meaningful.front()
                                               : tupleType(meaningful);
    if (failure)
    {
        const TypeDecl* result = *program.prelude->types.find(nameKey("Итог"));
        return make(compositeType(result, {success, failure}, {}), node, at->number);
    }
    return make(success, node, at->number);
}

void Analysis::checkSimultaneity(const std::vector<std::vector<Region*>>& groups, const std::string& kind)
{
    for (size_t number = 0; number < groups.size(); ++number)
    {
        for (size_t other = 0; other < number; ++other)
        {
            for (Region* loan : groups[number])
            {
                for (Region* earlier : groups[other])
                {
                    if (loan->place->root != earlier->place->root || !intersects(*loan->place, *earlier->place)
                        || !(loan->mutableBorrow || earlier->mutableBorrow))
                    {
                        continue;
                    }
                    const std::string& name = loan->place->root->name;
                    const std::string message = kind == "ветви" ? "`" + name
                            + say("` заимствован исключительно дважды, а ветви `вместе` выполняются одновременно",
                                "` is borrowed exclusively twice, and `вместе` branches run concurrently")
                                                                : "`" + name
                            + say("` заимствован исключительно, а аргументы одного вызова заимствуют одновременно",
                                "` is borrowed exclusively, and the arguments of one call borrow at the same time");
                    std::string hint = earlier->mutableBorrow
                        ? say("первое исключительное заимствование", "first exclusive borrow")
                        : say("первое заимствование", "first borrow");
                    if (kind == "ветви" && loan->place->type->kind == TypeKind::Array)
                    {
                        hint += say("; непересекающиеся части даёт `", "; disjoint parts come from `")
                            + text(earlier->site.node) + ".разделить(середина)`";
                    }
                    error(loan->site, 407, message, {Note{earlier->site, hint, nullptr}});
                }
            }
        }
    }
}

Value Analysis::closure(const Node* node, const TypePtr& expected)
{
    FunctionDecl& nested = closureStore.emplace_back();
    nested.name = "замыкание";
    nested.unit = unit;
    nested.node = node;
    nested.context = contexts.empty() ? nullptr : contexts.back();
    nested.requiresRegion = nested.context != nullptr;
    nested.closure = true;
    nested.headerReady = true;
    const std::vector<TypePtr> expectedParameters =
        expected && expected->kind == TypeKind::Function ? expected->items : std::vector<TypePtr>{};
    for (size_t index = 0; index < node->items.size(); ++index)
    {
        const Node* parameter = node->items[index];
        TypePtr type;
        if (parameter->type != nullptr)
        {
            type = resolveType(parameter->type, "параметр");
        }
        else if (index < expectedParameters.size())
        {
            type = expectedParameters[index];
        }
        else
        {
            type = unknownType("параметр");
        }
        nested.parameters.push_back(
            Parameter{parameter->name.value_or("_"), "обычный", type, false, parameter->mutableAccess, parameter});
    }
    if (node->text == "блок")
    {
        nested.body = node->body;
    }
    else
    {
        const Node* expression = node->body;
        Node& returned = program.synthesize();
        returned.kind = Kind::Return;
        returned.first = expression->first;
        returned.firstEnd = expression->firstEnd;
        returned.line = expression->line;
        returned.column = expression->column;
        returned.last = expression->last;
        returned.lastStart = expression->lastStart;
        returned.value = expression;
        Node& wrapper = program.synthesize();
        wrapper.kind = Kind::Block;
        wrapper.first = expression->first;
        wrapper.firstEnd = expression->firstEnd;
        wrapper.line = expression->line;
        wrapper.column = expression->column;
        wrapper.last = expression->last;
        wrapper.lastStart = expression->lastStart;
        wrapper.items.push_back(&returned);
        nested.body = &wrapper;
    }
    auto analysis = std::make_unique<Analysis>(program, nested, findings, this);
    analysis->typeArguments = typeArguments;
    analysis->runClosure(node->op == "копия");
    Analysis* inner = analysis.get();
    children.push_back(std::move(analysis));
    findings.nested.push_back(inner);
    TypePtr result = inner->closureResult();
    std::vector<Region*> captured;
    RegionMap replacements;
    std::string kind = "замыкание";
    const Binding* single = node->op == "копия" ? nullptr : singleReference(inner->captures);
    for (const Capture& entry : inner->captures)
    {
        PlacePtr outer = std::make_shared<Place>();
        outer->root = entry.outer;
        outer->type = entry.outer->type;
        outer->tracked = true;
        outer->writable = entry.outer->mutableAccess;
        outer->node = node;
        if (entry.outer == single)
        {
            const Value value = read(outer, node, "чтение");
            replacements[entry.region] = value.type->region;
            captured.push_back(value.type->region);
            continue;
        }
        if (node->op == "копия")
        {
            const Value value = read(outer, node, "значение");
            checkFrame(value.type, node, "`функ[копия]`");
            for (Region* region : regionsOf(value.type))
            {
                captured.push_back(region);
            }
            continue;
        }
        const bool mutableAccess = entry.kinds.contains("запись") || entry.kinds.contains("перемещение");
        if (mutableAccess)
        {
            kind = "изм";
        }
        const Value value = borrow(outer, mutableAccess, node);
        Region* loan = value.type->region;
        replacements[entry.region] = loan;
        captured.push_back(loan);
    }
    result = result ? substitute(result, replacements) : voidType();
    if (nested.context != nullptr && std::find(captured.begin(), captured.end(), nested.context) == captured.end())
    {
        captured.push_back(nested.context);
    }
    std::vector<TypePtr> parameters;
    for (const Parameter& parameter : nested.parameters)
    {
        parameters.push_back(parameter.type);
    }
    const bool tracked = !captured.empty();
    Value value = make(functionType(kind, std::move(parameters), result, std::move(captured)), node, currentNumber());
    value.tracked = tracked;
    return value;
}

const Binding* Analysis::singleReference(const std::vector<Capture>& captures)
{
    if (captures.size() != 1)
    {
        return nullptr;
    }
    const Capture& entry = captures.front();
    const TypePtr& type = entry.outer->type;
    if (entry.outer->mutableAccess || type->kind != TypeKind::Reference || type->mutableAccess
        || entry.kinds.contains("запись") || entry.kinds.contains("перемещение"))
    {
        return nullptr;
    }
    return entry.outer;
}

void Analysis::runClosure(bool copy)
{
    copyCapture = copy;
    const Node* item = function.node;
    point(PointKind::Start, siteOf(item));
    Scope* scope = enter("функция", item);
    if (function.context != nullptr)
    {
        contexts.push_back(function.context);
    }
    for (const Parameter& parameter : function.parameters)
    {
        const TypePtr type = freshCapsules(parameter.type, siteOf(parameter.node), parameter.name);
        Binding* binding =
            newBinding(parameter.name, type, parameter.mutableAccess, parameter.node, scope, false, true);
        declare(binding, parameter.node);
    }
    declaredResult = nullptr;
    for (const Node* statement : function.body->items)
    {
        this->statement(statement);
    }
    if (current != nullptr)
    {
        exitTo(scope, siteOf(function.body->lastToken(source)), "конец");
        functionExits.push_back(current);
    }
    scopes.pop_back();
    current = nullptr;
    exitPoint = point(PointKind::End, siteOf(item));
    for (Point* exit : functionExits)
    {
        if (exit != nullptr)
        {
            link(exit, exitPoint);
        }
    }
}

TypePtr Analysis::closureResult() const
{
    for (const TypePtr& type : closureResults)
    {
        if (type->kind != TypeKind::Unknown)
        {
            return type;
        }
    }
    return closureResults.empty() ? voidType() : closureResults.front();
}

Value Analysis::call(const Node* node, const TypePtr& expected, const std::string& mode)
{
    const Node* callee = node->function;
    if (callee->kind == Kind::Member)
    {
        const Node* object = callee->object;
        const bool freeName = object->kind == Kind::Name && findBinding(*object->name) == nullptr
            && !unit->constants.contains(nameKey(*object->name));
        if (!pathNotValue(object) && !freeName)
        {
            PlacePtr found = place(object);
            if (!found)
            {
                return make(unknownType("вызов"), node, currentNumber());
            }
            return callMethod(found, *callee->name, node->items, node, expected, mode);
        }
    }
    if (callee->kind == Kind::Name && findBinding(*callee->name) != nullptr)
    {
        const Value value = evaluate(callee, nullptr, "чтение");
        recordValueCall(node, callee);
        std::vector<Value> values;
        const size_t hung = pending.size();
        for (const Node* argument : node->items)
        {
            values.push_back(evaluate(argument));
            hang(values.back(), argument, say("вызова `", "call `") + text(callee) + "`");
        }
        pending.resize(hung);
        Point* at = point(PointKind::Call, siteOf(node));
        hold(value, at->number);
        for (const Value& argument : values)
        {
            hold(argument, at->number);
        }
        const TypePtr result =
            value.type->kind == TypeKind::Function && value.type->target ? value.type->target : voidType();
        return make(result, node, at->number);
    }
    if (callee->kind == Kind::Name)
    {
        const std::string key = nameKey(*callee->name);
        if (!unit->functions.contains(key) && !unit->constants.contains(key))
        {
            const TypePtr variant =
                startsUppercase(*callee->name) ? findVariant(*callee->name, expected, unit) : nullptr;
            if (variant && findType(*callee->name) == nullptr)
            {
                return variantValue(variant, *callee->name, node->items, node);
            }
        }
    }
    const Value callable = evaluate(callee, expected);
    const TypePtr type = callable.type;
    if (type->kind == TypeKind::Callable)
    {
        return callFunction(*type->functions.front(), nullptr, node->items, node, type->owner, expected, mode);
    }
    if (type->kind == TypeKind::TypeValue)
    {
        return callType(type->target, node, expected);
    }
    if (type->kind == TypeKind::Composite && callee->kind == Kind::Member
        && type->decl->variants.contains(nameKey(*callee->name)))
    {
        return variantValue(type, *callee->name, node->items, node);
    }
    if (type->kind == TypeKind::Function)
    {
        recordValueCall(node, callee);
        std::vector<Value> values;
        const size_t hung = pending.size();
        for (const Node* argument : node->items)
        {
            values.push_back(evaluate(argument));
            hang(values.back(), argument, say("вызова `", "call `") + text(callee) + "`");
        }
        pending.resize(hung);
        Point* at = point(PointKind::Call, siteOf(node));
        for (const Value& argument : values)
        {
            hold(argument, at->number);
        }
        hold(callable, at->number);
        return make(type->target ? type->target : voidType(), node, at->number);
    }
    throw Unsupported{"вызов " + show(type)};
}

Value Analysis::callType(const TypePtr& pattern, const Node* node, const TypePtr&)
{
    TypePtr type;
    try
    {
        type = program.resolveType(node, TypeScope{unit, typeArguments, nullptr},
            [this](const std::string&, const std::optional<std::string>&, Site site)
        { return program.regions.variable("тип", std::move(site)); });
    }
    catch (const ProgramError&)
    {
        type = pattern;
    }
    return make(typeValue(type), node, currentNumber());
}

Value Analysis::callMethod(PlacePtr target, const std::string& name, const std::vector<const Node*>& arguments,
    const Node* node, const TypePtr& expected, const std::string& mode)
{
    const TypePtr inner = stripReferences(target->type);
    if (inner->kind == TypeKind::TypeValue)
    {
        return callByType(inner->target, name, arguments, node, expected);
    }
    if (inner->kind == TypeKind::Slice && !inner->string)
    {
        return sliceMethod(target, name, arguments, node, expected);
    }
    if (inner->kind == TypeKind::RegValue)
    {
        return regionMethod(target, name, arguments, node);
    }
    if (inner->kind == TypeKind::TypeParameter || (inner->kind == TypeKind::Unknown && inner->name == "дин"))
    {
        if (inner->kind == TypeKind::Unknown)
        {
            SuspensionEntry entry{SuspensionEntry::Kind::Value, nullptr, node, {}, std::nullopt, {}};
            entry.dynamic = true;
            recordSuspension(std::move(entry));
        }
        return traitMethod(target, arguments, node);
    }
    if (inner->simple("указатель") && name == "доНуля")
    {
        const Value pointer = read(target, node->function->object, "чтение");
        Point* at = point(PointKind::Call, siteOf(node));
        hold(pointer, at->number);
        return make(sliceType(false, program.regions.staticRegion(), byteType()), node, at->number);
    }
    Ordered<FunctionDecl*>* methods = program.methodsOf(inner);
    FunctionDecl** method = methods != nullptr ? methods->find(nameKey(name)) : nullptr;
    if (method == nullptr)
    {
        throw Unsupported{"нет метода " + name + " у " + show(inner)};
    }
    return callFunction(**method, target, arguments, node, nullptr, expected, mode);
}

Value Analysis::callByType(const TypePtr& type, const std::string& name, const std::vector<const Node*>& arguments,
    const Node* node, const TypePtr& expected)
{
    Ordered<FunctionDecl*>* methods = program.methodsOf(type);
    FunctionDecl** method = methods != nullptr ? methods->find(nameKey(name)) : nullptr;
    if (method == nullptr)
    {
        throw Unsupported{"нет " + name + " у " + show(type)};
    }
    return callFunction(**method, nullptr, arguments, node, type, expected);
}

Value Analysis::sliceMethod(PlacePtr target, const std::string& name, const std::vector<const Node*>& arguments,
    const Node* node, const TypePtr&)
{
    const Value sliced = read(target, node->function->object, "чтение");
    const TypePtr type = stripReferences(sliced.type);
    std::vector<Value> values;
    for (const Node* argument : arguments)
    {
        values.push_back(evaluate(argument));
    }
    Point* at = point(PointKind::Call, siteOf(node));
    hold(sliced, at->number);
    for (const Value& value : values)
    {
        hold(value, at->number);
    }
    if (name == "перечислить")
    {
        const TypeDecl* enumeration = *program.prelude->types.find(nameKey("ПеречислениеМассива"));
        Value result = make(compositeType(enumeration, {type->target}, {type->region}), node, at->number);
        result.tracked = sliced.tracked;
        return result;
    }
    if (name == "разделить")
    {
        const TypePtr half = sliceType(type->mutableAccess, type->region, type->target);
        Value result =
            make(tupleType({half, sliceType(type->mutableAccess, type->region, type->target)}), node, at->number);
        result.tracked = sliced.tracked;
        return result;
    }
    if (name == "указатель")
    {
        return make(simpleType("указатель"), node, at->number);
    }
    throw Unsupported{"метод среза " + name};
}

Value Analysis::traitMethod(PlacePtr target, const std::vector<const Node*>& arguments, const Node* node)
{
    const Value receiver = read(target, node->function->object, "чтение");
    std::vector<Value> values;
    for (const Node* argument : arguments)
    {
        values.push_back(evaluate(argument));
    }
    Point* at = point(PointKind::Call, siteOf(node));
    hold(receiver, at->number);
    for (const Value& value : values)
    {
        hold(value, at->number);
    }
    return make(unknownType("типаж"), node, at->number);
}

Value Analysis::regionMethod(
    PlacePtr target, const std::string& name, const std::vector<const Node*>&, const Node* node)
{
    if (name == "сбросить" || name == "освободить")
    {
        const Value value = read(target, node->function->object, "значение");
        Region* region = target->root != nullptr ? target->root->reg : nullptr;
        Point* at = point(PointKind::Call, siteOf(node));
        if (region != nullptr && region->hasEnds)
        {
            PointData data;
            data.region = region;
            point(PointKind::AbsorbRegion, siteOf(node), data);
            region->ends.push_back(current->number);
        }
        if (name == "сбросить")
        {
            Region* created = program.regions.make(
                RegionKind::Value, target->root != nullptr ? target->root->name : "регион", siteOf(node));
            created->hasEnds = true;
            valueRegions.push_back(created);
            return make(regValueType(created), node, at->number);
        }
        return make(voidType(), node, at->number);
    }
    throw Unsupported{"метод региона " + name};
}

Value Analysis::callFunction(FunctionDecl& callee, PlacePtr receiver, const std::vector<const Node*>& givenArguments,
    const Node* node, const TypePtr& owner, const TypePtr&, const std::string&)
{
    program.header(callee);
    if (callee.unit->name == PRELUDE && callee.name == "выделить" && callee.owner != nullptr
        && callee.owner->name == "Регион")
    {
        return allocate(givenArguments, node);
    }
    if (callee.unit->name == MEMORY && callee.name == "новыйРегион")
    {
        for (const Node* argument : givenArguments)
        {
            evaluate(argument);
        }
        Point* at = point(PointKind::Call, siteOf(node));
        Region* region = program.regions.make(RegionKind::Value, "регион", siteOf(node));
        region->hasEnds = true;
        valueRegions.push_back(region);
        return make(regValueType(region), node, at->number);
    }
    RegionMap theta;
    for (Region* region : callee.signatureRegions)
    {
        theta[region] = program.regions.variable("θ " + callee.fullName(), siteOf(node));
    }
    if (callee.context != nullptr)
    {
        if (!contexts.empty())
        {
            theta[callee.context] = contexts.back();
        }
        else
        {
            theta[callee.context] = program.regions.make(RegionKind::Signature, "контекст отсутствует", siteOf(node));
            note(node, callee.fullName() + " требует Регион вне региона");
        }
        if (callee.builtin && owner && owner->kind == TypeKind::Composite)
        {
            for (const TypePtr& argument : owner->items)
            {
                for (Region* region : regionsOf(argument))
                {
                    ConstraintData data;
                    data.present = true;
                    data.function = &callee;
                    constrain(region, theta[callee.context], siteOf(node), "хранимость", data);
                }
            }
        }
    }
    TypeMap types;
    if (owner && owner->kind == TypeKind::Composite)
    {
        const std::vector<std::string>& names =
            !callee.ownerParameters.empty() ? callee.ownerParameters : owner->decl->typeParameters;
        for (size_t index = 0; index < std::min(names.size(), owner->items.size()); ++index)
        {
            if (owner->items[index]->kind != TypeKind::Unknown)
            {
                types[nameKey(names[index])] = owner->items[index];
            }
        }
    }
    std::vector<const Parameter*> parameters;
    std::vector<const Parameter*> comptime;
    for (const Parameter& parameter : callee.parameters)
    {
        (parameter.comptime ? comptime : parameters).push_back(&parameter);
    }
    std::vector<const Node*> arguments = givenArguments;
    size_t ordinary = 0;
    bool pack = false;
    for (const Parameter* parameter : parameters)
    {
        if (!selfForm(parameter->form))
        {
            ++ordinary;
            pack = pack || parameter->form == "пакет";
        }
    }
    if (!comptime.empty() && !pack && arguments.size() == ordinary + comptime.size())
    {
        for (size_t index = 0; index < comptime.size(); ++index)
        {
            const Value value = evaluate(arguments[index]);
            if (value.type->kind == TypeKind::TypeValue)
            {
                types[nameKey(comptime[index]->name)] = value.type->target;
            }
        }
        arguments.erase(arguments.begin(), arguments.begin() + static_cast<std::ptrdiff_t>(comptime.size()));
    }
    if (callee.unit->name == CHANNEL && callee.name == "новый")
    {
        if (const auto found = types.find(nameKey("Т")); found != types.end())
        {
            checkChannelType(found->second, node, callee);
        }
    }
    const Parameter* selfParameter = nullptr;
    PlacePtr receiverPlace = receiver;
    bool hasReceiver = false;
    if (!parameters.empty() && selfForm(parameters.front()->form))
    {
        selfParameter = parameters.front();
        parameters.erase(parameters.begin());
        if (!receiverPlace && !arguments.empty())
        {
            receiverPlace = place(arguments.front());
            arguments.erase(arguments.begin());
        }
        hasReceiver = true;
        if (receiverPlace)
        {
            const TypePtr receiverType = stripReferences(receiverPlace->type);
            const TypePtr pattern =
                selfParameter->type->kind == TypeKind::Reference ? selfParameter->type->target : selfParameter->type;
            const std::set<std::string> earlier = boundNames(types);
            unify(pattern, receiverType, types);
            freshenBound(types, earlier, receiverPlace->node != nullptr ? receiverPlace->node : node);
        }
    }
    struct Passed
    {
        const Parameter* parameter;
        Value value;
        const Node* argument;
    };
    std::vector<Passed> values;
    std::vector<std::vector<Region*>> groups;
    std::optional<Value> receiverValue;
    const std::vector<std::string> open = substitutionParameters(callee);
    const size_t hung = pending.size();
    const std::string consumer = say("вызова `", "call `") + callee.name + "`";
    const Node* receiverNode = node->function != nullptr && node->function->kind == Kind::Member
        ? node->function->object
        : (receiverPlace ? receiverPlace->node : nullptr);
    if (hasReceiver && selfParameter->form == "сам" && receiverPlace)
    {
        const size_t before = borrows.size();
        receiverValue = read(receiverPlace, receiverNode, "значение");
        groups.push_back(since(borrows, before));
        hang(*receiverValue, receiverNode, consumer);
    }
    for (size_t number = 0; number < parameters.size(); ++number)
    {
        const Parameter* parameter = parameters[number];
        if (parameter->form == "пакет")
        {
            for (size_t index = number; index < arguments.size(); ++index)
            {
                const size_t before = borrows.size();
                const Value value = packArgument(arguments[index]);
                values.push_back(Passed{nullptr, value, arguments[index]});
                groups.push_back(since(borrows, before));
            }
            break;
        }
        if (number >= arguments.size())
        {
            break;
        }
        const Node* argument = arguments[number];
        TypeMap expected = types;
        for (const std::string& name : open)
        {
            expected.try_emplace(nameKey(name), unknownType("т"));
        }
        const TypePtr wanted = substitute(parameter->type, theta, &expected);
        const size_t before = borrows.size();
        const Value value = evaluate(argument, wanted, "значение");
        groups.push_back(since(borrows, before));
        const std::set<std::string> earlier = boundNames(types);
        unify(parameter->type, value.type, types);
        freshenBound(types, earlier, argument);
        values.push_back(Passed{parameter, value, argument});
        hang(value, argument, consumer);
    }
    pending.resize(hung);
    if (hasReceiver && receiverPlace && selfParameter->form != "сам")
    {
        const size_t before = borrows.size();
        receiverValue = passReceiver(*selfParameter, receiverPlace, node);
        groups.push_back(since(borrows, before));
    }
    checkSimultaneity(groups, "аргументы");
    if (callee.unit->name == MEMORY && callee.name == "заменить")
    {
        for (const Passed& passed : values)
        {
            if (passed.parameter != nullptr && passed.parameter->name == "место"
                && passed.value.type->kind == TypeKind::Reference && containsCapsule(passed.value.type->target))
            {
                error(siteOf(passed.argument), 418,
                    say("`память.заменить` перезаписывает капсулу `", "`память.заменить` overwrites capsule `")
                        + text(passed.argument)
                        + say("` вместе с её полем `Рег`: ссылки в её арену пережили бы её; целиком капсулу меняет "
                              "только владелец места",
                            "` together with its `Рег` field: references into its arena would outlive it; only the "
                            "owner of the place replaces a capsule as a whole"));
            }
        }
    }
    if (hasReceiver && receiverValue)
    {
        ConstraintData data;
        data.present = true;
        data.function = &callee;
        data.parameter = selfParameter;
        subtype(receiverValue->type, substitute(selfParameter->type, theta, &types), siteOf(receiverValue->node),
            "аргумент", data);
    }
    for (const Passed& passed : values)
    {
        if (passed.parameter == nullptr)
        {
            continue;
        }
        ConstraintData data;
        data.present = true;
        data.function = &callee;
        data.parameter = passed.parameter;
        subtype(passed.value.type, substitute(passed.parameter->type, theta, &types), siteOf(passed.argument),
            "аргумент", data);
        if (inSpawn)
        {
            checkFrame(passed.value.type, passed.argument, "`запуск`");
            for (Region* region : regionsOf(passed.value.type))
            {
                ConstraintData task;
                task.present = true;
                task.function = &callee;
                constrain(region, program.regions.taskRegion(), siteOf(passed.argument), "задача", task);
            }
            if (containsArena(passed.value.type))
            {
                error(siteOf(passed.argument), 415,
                    "`" + text(passed.argument)
                        + say("` даёт задаче право выделять в арене родителя",
                            "` gives the task the right to allocate in the parent's arena"));
            }
        }
        if (inTogether)
        {
            std::vector<Region*> top;
            if ((passed.value.type->kind == TypeKind::Reference || passed.value.type->kind == TypeKind::Slice)
                && passed.value.type->mutableAccess)
            {
                top.push_back(passed.value.type->region);
            }
            for (Region* region : top)
            {
                branchRequirements.push_back(BranchRequirement{region, passed.argument, node, "верх"});
            }
            if (containsArena(passed.value.type, 0, true))
            {
                error(siteOf(passed.argument), 416,
                    say("через `", "through `") + text(passed.argument)
                        + say("` ветвь получает право выделять в общей арене",
                            "` a branch gets the right to allocate in a shared arena"));
            }
            else
            {
                for (Region* region : mutableRegions(passed.value.type))
                {
                    if (std::find(top.begin(), top.end(), region) == top.end())
                    {
                        branchRequirements.push_back(BranchRequirement{region, passed.argument, node, "вложенный"});
                    }
                }
            }
        }
    }
    const auto mapped = [&theta](Region* region)
    {
        const auto found = theta.find(region);
        return found == theta.end() ? region : found->second;
    };
    for (const Contract& contract : callee.contract)
    {
        ConstraintData data;
        data.present = true;
        data.function = &callee;
        data.reason = contract.reason;
        data.pair = {contract.large, contract.small};
        data.hasPair = true;
        constrain(mapped(contract.large), mapped(contract.small), siteOf(node), "контракт", data);
    }
    PointData pointData;
    pointData.function = &callee;
    Point* at = point(PointKind::Call, siteOf(node), pointData);
    for (const Passed& passed : values)
    {
        hold(passed.value, at->number);
    }
    if (receiverValue)
    {
        hold(receiverValue, at->number);
    }
    TypePtr result = callee.result ? substitute(callee.result, theta, &types) : voidType();
    ordinaryObject(result, node);
    if (callee.unit->name == PRELUDE && owner && owner->kind == TypeKind::Composite
        && (owner->decl->name == "Уник" || owner->decl->name == "Массив"))
    {
        std::vector<TypePtr> held = owner->items;
        for (const std::string& name : callee.ownerParameters)
        {
            if (const auto found = types.find(nameKey(name)); found != types.end())
            {
                held.push_back(found->second);
            }
        }
        for (const TypePtr& item : held)
        {
            checkFrame(item, node, "`" + owner->decl->name + "`");
        }
    }
    if (callee.unit->name == MEMORY && callee.name == "данные" && result->kind == TypeKind::Reference)
    {
        Region* loan = result->region;
        result = referenceType(
            result->mutableAccess, loan, replaceCapsules(result->target, [loan](const TypePtr&) { return loan; }));
    }
    bool tracked = receiverValue && receiverValue->tracked;
    for (const Passed& passed : values)
    {
        tracked = tracked || passed.value.tracked;
    }
    Value made = make(result, node, at->number);
    made.tracked = tracked && !regionsOf(result).empty();
    SuspensionEntry entry{SuspensionEntry::Kind::Call, &callee, node, {}, std::nullopt, {}};
    for (const Passed& passed : values)
    {
        if (passed.parameter != nullptr && passed.argument->kind == Kind::Closure)
        {
            entry.closures.emplace_back(passed.parameter->name, passed.argument);
        }
    }
    recordSuspension(std::move(entry));
    instantiate(callee, types, node, theta);
    return made;
}

namespace
{

bool definite(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Simple:
    case TypeKind::Arena:
    case TypeKind::RegValue:
        return true;
    case TypeKind::Reference:
    case TypeKind::Slice:
    case TypeKind::Array:
    case TypeKind::Optional:
        return definite(type->target);
    case TypeKind::Tuple:
    case TypeKind::Composite:
        return std::all_of(type->items.begin(), type->items.end(), definite);
    case TypeKind::Function:
        return std::all_of(type->items.begin(), type->items.end(), definite)
            && (!type->target || definite(type->target));
    default:
        return false;
    }
}

}

std::vector<std::string> Analysis::substitutionParameters(const FunctionDecl& callee) const
{
    std::vector<std::string> names;
    for (const Parameter& parameter : callee.parameters)
    {
        if (parameter.comptime && typeParameterOf(callee, parameter))
        {
            names.push_back(parameter.name);
        }
    }
    names.insert(names.end(), callee.ownerParameters.begin(), callee.ownerParameters.end());
    return names;
}

bool Analysis::typeParameterOf(const FunctionDecl& callee, const Parameter& parameter) const
{
    const Node* bound = parameter.node != nullptr ? parameter.node->type : nullptr;
    if (bound == nullptr || bound->kind != Kind::Name || !bound->name)
    {
        return false;
    }
    if (*bound->name == "тип")
    {
        return true;
    }
    return callee.unit->traits.contains(*bound->name)
        || (program.prelude != nullptr && program.prelude->traits.contains(*bound->name));
}

InstanceState& Analysis::instanceState()
{
    if (!findings.instances)
    {
        findings.instances = std::make_shared<InstanceState>();
    }
    return *findings.instances;
}

std::pair<std::vector<Finding>, std::vector<Contract>> Analysis::checkInstance(
    FunctionDecl& callee, const TypeMap& types)
{
    Findings captured;
    captured.instances = findings.instances;
    captured.suspension = findings.suspension;
    std::vector<Contract> contract;
    try
    {
        Analysis analysis(program, callee, captured, nullptr, &types);
        analysis.run();
        contract = Solver(analysis, captured).run();
        for (Analysis* nested : captured.nested)
        {
            Solver(*nested, captured).run();
        }
    }
    catch (const ProgramError&)
    {
    }
    catch (const Unsupported&)
    {
    }
    return {std::move(captured.items), std::move(contract)};
}

void Analysis::applyInstanceContract(FunctionDecl& callee, const InstanceRecord& record,
    const std::vector<Region*>& callRegions, const RegionMap& theta, const Node* call)
{
    RegionMap correspondence;
    for (size_t index = 0; index < record.fresh.size() && index < callRegions.size(); ++index)
    {
        correspondence[record.fresh[index]] = callRegions[index];
    }
    const auto mapped = [&](Region* region) -> Region*
    {
        if (const auto found = correspondence.find(region); found != correspondence.end())
        {
            return found->second;
        }
        const auto found = theta.find(region);
        return found == theta.end() ? region : found->second;
    };
    for (const Contract& contract : record.contract)
    {
        if (!correspondence.contains(contract.large) && !correspondence.contains(contract.small))
        {
            continue;
        }
        ConstraintData data;
        data.present = true;
        data.function = &callee;
        data.reason = contract.reason;
        data.pair = {contract.large, contract.small};
        data.hasPair = true;
        constrain(mapped(contract.large), mapped(contract.small), siteOf(call), "контракт", data);
    }
}

void Analysis::instantiate(FunctionDecl& callee, const TypeMap& types, const Node* call, const RegionMap& theta)
{
    if (callee.body == nullptr || callee.builtin)
    {
        return;
    }
    const std::vector<std::string> names = substitutionParameters(callee);
    if (names.empty())
    {
        return;
    }
    TypeMap binding;
    for (const std::string& name : names)
    {
        const auto found = types.find(nameKey(name));
        if (found == types.end() || !definite(found->second))
        {
            return;
        }
        binding[nameKey(name)] = found->second;
    }
    std::vector<Region*> callRegions;
    for (const std::string& name : names)
    {
        for (Region* region : regionsOf(binding[nameKey(name)]))
        {
            if (std::find(callRegions.begin(), callRegions.end(), region) == callRegions.end())
            {
                callRegions.push_back(region);
            }
        }
    }
    InstanceState& state = instanceState();
    std::string key = callee.unit->name + ":" + std::to_string(callee.node->first);
    for (const std::string& name : names)
    {
        key += "|" + name + "=" + show(binding[nameKey(name)]);
    }
    if (state.started.contains(key))
    {
        if (const auto record = state.records.find(key); record != state.records.end())
        {
            applyInstanceContract(callee, record->second, callRegions, theta, call);
        }
        return;
    }
    if (state.depth >= INSTANCE_LIMIT)
    {
        error(siteOf(call), 325,
            say("подстановка `компил`-параметров глубже ", "`компил` substitution is nested deeper than ")
                + std::to_string(INSTANCE_LIMIT) + say(" уровней: `", " levels: `") + callee.name
                + say("` подставляет сам себя с растущими типами", "` instantiates itself with growing types"));
        return;
    }
    state.started.insert(key);
    if (!state.bases.contains(&callee))
    {
        state.bases[&callee] = {};
        ++state.depth;
        const std::vector<Finding> base = checkInstance(callee, TypeMap{}).first;
        --state.depth;
        std::set<std::pair<uint16_t, uint32_t>> keys;
        for (const Finding& finding : base)
        {
            keys.insert({finding.code, finding.site.offset()});
        }
        state.bases[&callee] = keys;
    }
    const std::set<std::pair<uint16_t, uint32_t>> base = state.bases[&callee];
    RegionMap fresh;
    std::vector<Region*> freshOrder;
    for (Region* region : callRegions)
    {
        Region* created =
            program.regions.make(RegionKind::Signature, region->name.empty() ? "т" : region->name, siteOf(callee.node));
        created->role = "внешний";
        created->parameter = names.front();
        fresh[region] = created;
        freshOrder.push_back(created);
    }
    FunctionDecl* instance = &callee;
    if (!fresh.empty())
    {
        instance = &program.cloneFunction(callee);
        instance->signatureRegions.insert(instance->signatureRegions.end(), freshOrder.begin(), freshOrder.end());
    }
    TypeMap freshBinding;
    for (const auto& [name, type] : binding)
    {
        freshBinding[name] = substitute(type, fresh, nullptr);
    }
    ++state.depth;
    auto [found, contract] = checkInstance(*instance, freshBinding);
    --state.depth;
    state.records[key] = InstanceRecord{freshOrder, std::move(contract)};
    std::string shown;
    for (const std::string& name : names)
    {
        shown += (shown.empty() ? "`" : ", `") + name + " = " + show(binding[nameKey(name)]) + "`";
    }
    for (const Finding& inner : found)
    {
        if (base.contains({inner.code, inner.site.offset()}))
        {
            continue;
        }
        std::string message = inner.code == 325
            ? inner.message
            : say("при подстановке ", "with ") + shown + say(" в `", " in `") + callee.name + "`: " + inner.message;
        std::vector<Note> notes;
        if (inner.unit == unit)
        {
            std::string anchor = inner.anchor;
            if (anchor.empty() && inner.site.node != nullptr && inner.site.node->kind == Kind::Prefix
                && inner.site.node->op == "попытка")
            {
                anchor = "попытка";
            }
            Site place = inner.site;
            if (!anchor.empty())
            {
                const uint32_t offset = inner.site.offset();
                place = Site{nullptr, Token{offset, offset + static_cast<uint32_t>(anchor.size()), anchor}};
            }
            notes.push_back(Note{place, say("здесь в теле `", "here in the body of `") + callee.name + "`", unit});
            for (const Note& note : inner.notes)
            {
                const bool repeated = std::any_of(notes.begin(), notes.end(), [&](const Note& seen)
                { return seen.site.offset() == note.site.offset() && seen.text == note.text; });
                if (!repeated)
                {
                    notes.push_back(note);
                }
            }
        }
        else
        {
            const auto [line, column] = inner.unit->tree->position(inner.site.offset());
            message += say(" (модуль `", " (module `") + inner.unit->name + "`, " + std::to_string(line) + ":"
                + std::to_string(column) + ")";
        }
        error(siteOf(call), inner.code, std::move(message), std::move(notes));
    }
    applyInstanceContract(callee, state.records[key], callRegions, theta, call);
}

void Analysis::checkChannelType(const TypePtr& type, const Node* node, FunctionDecl& callee)
{
    checkFrame(type, node, say("канал", "a channel"));
    for (Region* region : regionsOf(type))
    {
        ConstraintData data;
        data.present = true;
        data.function = &callee;
        constrain(region, program.regions.taskRegion(), siteOf(node), "задача", data);
    }
    if (!portable(type))
    {
        error(siteOf(node), 419,
            say("в канал кладут только память: `", "only memory goes into a channel: `") + show(type)
                + say("` держит ресурс ОС, а остаток буфера рантайм освобождает сам, без `закрыть()`",
                    "` holds an OS resource, and the runtime frees the rest of the buffer itself, without "
                    "`закрыть()`"));
    }
}

Value Analysis::packArgument(const Node* argument)
{
    const bool placeLike =
        argument->kind == Kind::Name || argument->kind == Kind::Member || argument->kind == Kind::Index;
    if (placeLike && !pathNotValue(argument)
        && !(argument->kind == Kind::Name && findBinding(*argument->name) == nullptr))
    {
        if (PlacePtr found = place(argument))
        {
            return borrow(found, false, argument);
        }
    }
    return evaluate(argument, nullptr, "чтение");
}

Value Analysis::passReceiver(const Parameter& parameter, PlacePtr target, const Node* node)
{
    const TypePtr type = target->type;
    const bool needsMutable = parameter.form == "&изм сам";
    const Node* object = node->function != nullptr && node->function->kind == Kind::Member
        ? node->function->object
        : (target->node != nullptr ? target->node : node);
    if (type->kind == TypeKind::Reference)
    {
        const Value value = read(target, object, "чтение");
        if (needsMutable && !type->mutableAccess)
        {
            const std::string method =
                node->function != nullptr && node->function->kind == Kind::Member ? *node->function->name : "";
            error(siteOf(object), 406,
                say("метод `", "method `") + method
                    + say("` пишет через `&изм сам`, а `", "` writes through `&изм сам`, but `") + text(object)
                    + say("` — ссылка для чтения", "` is a read-only reference"));
        }
        if (target->root != nullptr && target->root->capture != nullptr)
        {
            markCapture(target->root, needsMutable ? "запись" : "чтение");
        }
        return value;
    }
    return borrow(target, needsMutable, object);
}

std::set<std::string> Analysis::boundNames(const TypeMap& types)
{
    std::set<std::string> names;
    for (const auto& [name, type] : types)
    {
        names.insert(name);
    }
    return names;
}

void Analysis::freshenBound(TypeMap& types, const std::set<std::string>& earlier, const Node* node)
{
    for (auto& [name, type] : types)
    {
        if (!earlier.contains(name))
        {
            type = fresh(type, siteOf(node), "т");
        }
    }
}

void Analysis::unify(const TypePtr& pattern, const TypePtr& type, TypeMap& types)
{
    if (!pattern || !type)
    {
        return;
    }
    if (pattern->kind == TypeKind::TypeParameter)
    {
        const std::string key = nameKey(pattern->name);
        if (!types.contains(key) && type->kind != TypeKind::Unknown)
        {
            types[key] = type;
        }
        return;
    }
    if ((pattern->kind == TypeKind::Reference && type->kind == TypeKind::Reference)
        || (pattern->kind == TypeKind::Slice && type->kind == TypeKind::Slice)
        || (pattern->kind == TypeKind::Optional && type->kind == TypeKind::Optional))
    {
        unify(pattern->target, type->target, types);
    }
    else if (pattern->kind == TypeKind::Optional)
    {
        unify(pattern->target, type, types);
    }
    else if ((pattern->kind == TypeKind::Composite && type->kind == TypeKind::Composite && pattern->decl == type->decl)
        || (pattern->kind == TypeKind::Tuple && type->kind == TypeKind::Tuple))
    {
        for (size_t index = 0; index < std::min(pattern->items.size(), type->items.size()); ++index)
        {
            unify(pattern->items[index], type->items[index], types);
        }
    }
    else if (pattern->kind == TypeKind::Function && type->kind == TypeKind::Function)
    {
        if (pattern->target && type->target)
        {
            unify(pattern->target, type->target, types);
        }
    }
}

Value Analysis::allocate(const std::vector<const Node*>& arguments, const Node* node)
{
    std::optional<Value> value;
    if (!arguments.empty())
    {
        value = evaluate(arguments.back());
    }
    Region* context = contexts.empty() ? nullptr : contexts.back();
    if (context == nullptr)
    {
        note(node, "выделить вне региона");
        context = program.regions.make(RegionKind::Signature, "контекст отсутствует", siteOf(node));
    }
    if (!value)
    {
        return make(unknownType("выделить"), node, currentNumber());
    }
    if (linear(value->type))
    {
        error(siteOf(arguments.back()), 413,
            say("линейное значение типа `", "linear value of type `") + show(value->type)
                + say("` нельзя разместить в регионе: сброс региона потерял бы его",
                    "` cannot be placed in a region: resetting the region would lose it"));
    }
    checkFrame(value->type, arguments.back(), say("регион", "a region"));
    const TypePtr object = fresh(value->type, siteOf(node), "объект");
    ConstraintData data;
    data.present = true;
    data.context = context;
    subtype(value->type, object, siteOf(arguments.back()), "выделение", data);
    for (Region* region : regionsOf(object))
    {
        constrain(region, context, siteOf(arguments.back()), "хранимость", data);
    }
    Point* at = point(PointKind::Call, siteOf(node));
    hold(value, at->number);
    return make(referenceType(true, context, object), node, at->number);
}

}
