#include "sema/memory/types.hpp"

#include "sema/memory/program.hpp"
#include "sema/naming.hpp"

namespace splav::memory
{

Site::operator bool() const
{
    return node != nullptr || token.has_value();
}

uint32_t Site::offset() const
{
    return node != nullptr ? node->first : token ? token->offset : 0;
}

Site siteOf(const Node* node)
{
    return Site{node, std::nullopt};
}

Site siteOf(const Token& token)
{
    return Site{nullptr, token};
}

bool Region::concrete() const
{
    return kind != RegionKind::Variable;
}

RegionPool::RegionPool()
{
    staticOne = make(RegionKind::Static, "статич");
    taskOne = make(RegionKind::Task, "задача");
    objectOne = make(RegionKind::Object, "объект");
}

Region* RegionPool::make(RegionKind kind, std::string name, Site site)
{
    Region& region = regions.emplace_back();
    region.kind = kind;
    region.name = std::move(name);
    region.site = std::move(site);
    region.number = next++;
    return &region;
}

Region* RegionPool::variable(std::string origin, Site site)
{
    return make(RegionKind::Variable, std::move(origin), std::move(site));
}

Region* RegionPool::staticRegion()
{
    return staticOne;
}

Region* RegionPool::taskRegion()
{
    return taskOne;
}

Region* RegionPool::objectRegion()
{
    return objectOne;
}

bool Type::is(TypeKind wanted) const
{
    return kind == wanted;
}

bool Type::simple(std::string_view wanted) const
{
    return kind == TypeKind::Simple && name == wanted;
}

namespace
{

std::shared_ptr<Type> make(TypeKind kind)
{
    auto type = std::make_shared<Type>();
    type->kind = kind;
    return type;
}

}

TypePtr simpleType(std::string name)
{
    auto type = make(TypeKind::Simple);
    type->name = std::move(name);
    return type;
}

TypePtr unknownType(std::string reason)
{
    auto type = make(TypeKind::Unknown);
    type->name = std::move(reason);
    return type;
}

TypePtr typeParameter(std::string name)
{
    auto type = make(TypeKind::TypeParameter);
    type->name = std::move(name);
    return type;
}

TypePtr referenceType(bool mutableAccess, Region* region, TypePtr target)
{
    auto type = make(TypeKind::Reference);
    type->mutableAccess = mutableAccess;
    type->region = region;
    type->target = std::move(target);
    return type;
}

TypePtr sliceType(bool mutableAccess, Region* region, TypePtr element, bool string)
{
    auto type = make(TypeKind::Slice);
    type->mutableAccess = mutableAccess;
    type->region = region;
    type->target = std::move(element);
    type->string = string;
    return type;
}

TypePtr stringType(Region* region)
{
    return sliceType(false, region, byteType(), true);
}

TypePtr arrayType(TypePtr element, const Node* length)
{
    auto type = make(TypeKind::Array);
    type->target = std::move(element);
    type->length = length;
    return type;
}

TypePtr optionalType(TypePtr inner)
{
    auto type = make(TypeKind::Optional);
    type->target = std::move(inner);
    return type;
}

TypePtr tupleType(std::vector<TypePtr> items)
{
    auto type = make(TypeKind::Tuple);
    type->items = std::move(items);
    return type;
}

TypePtr compositeType(const TypeDecl* decl, std::vector<TypePtr> types, std::vector<Region*> regions)
{
    auto type = make(TypeKind::Composite);
    type->decl = decl;
    type->items = std::move(types);
    type->regions = std::move(regions);
    return type;
}

TypePtr arenaType(Region* region)
{
    auto type = make(TypeKind::Arena);
    type->region = region;
    return type;
}

TypePtr regValueType(Region* region)
{
    auto type = make(TypeKind::RegValue);
    type->region = region;
    return type;
}

TypePtr functionType(std::string kind, std::vector<TypePtr> parameters, TypePtr result, std::vector<Region*> captured)
{
    auto type = make(TypeKind::Function);
    type->name = std::move(kind);
    type->items = std::move(parameters);
    type->target = std::move(result);
    type->regions = std::move(captured);
    return type;
}

TypePtr typeValue(TypePtr inner)
{
    auto type = make(TypeKind::TypeValue);
    type->target = std::move(inner);
    return type;
}

TypePtr moduleValue(Unit* unit)
{
    auto type = make(TypeKind::ModuleValue);
    type->unit = unit;
    return type;
}

TypePtr callableType(std::vector<FunctionDecl*> functions, TypePtr owner)
{
    auto type = make(TypeKind::Callable);
    type->functions = std::move(functions);
    type->owner = std::move(owner);
    return type;
}

TypePtr voidType()
{
    static const TypePtr type = simpleType("пусто");
    return type;
}

TypePtr neverType()
{
    static const TypePtr type = simpleType("никогда");
    return type;
}

TypePtr boolType()
{
    static const TypePtr type = simpleType("бул");
    return type;
}

TypePtr sizeType()
{
    static const TypePtr type = simpleType("разм");
    return type;
}

TypePtr metaType()
{
    static const TypePtr type = simpleType("тип");
    return type;
}

TypePtr byteType()
{
    static const TypePtr type = simpleType("н8");
    return type;
}

TypePtr charType()
{
    static const TypePtr type = simpleType("сим");
    return type;
}

void collect(const TypePtr& type, Variance& into, bool invariant)
{
    if (!type)
    {
        return;
    }
    switch (type->kind)
    {
    case TypeKind::Reference:
    case TypeKind::Slice:
        into.emplace_back(type->region, invariant);
        collect(type->target, into, type->mutableAccess ? true : invariant);
        return;
    case TypeKind::Array:
    case TypeKind::Optional:
        collect(type->target, into, invariant);
        return;
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            collect(item, into, invariant);
        }
        return;
    case TypeKind::Composite:
        for (size_t index = 0; index < type->regions.size(); ++index)
        {
            if (index == 0 && capsule(type->decl))
            {
                continue;
            }
            into.emplace_back(type->regions[index], type->decl->invariantRegion(index) ? true : invariant);
        }
        for (size_t index = 0; index < type->items.size(); ++index)
        {
            collect(type->items[index], into, type->decl->invariantType(index) ? true : invariant);
        }
        return;
    case TypeKind::Arena:
        into.emplace_back(type->region, true);
        return;
    case TypeKind::Function:
        for (Region* region : type->regions)
        {
            into.emplace_back(region, invariant);
        }
        for (const TypePtr& parameter : type->items)
        {
            collect(parameter, into, true);
        }
        collect(type->target, into, invariant);
        return;
    default:
        return;
    }
}

Variance collectWithVariance(const TypePtr& type)
{
    Variance result;
    collect(type, result, false);
    return result;
}

std::vector<Region*> regionsOf(const TypePtr& type)
{
    std::vector<Region*> result;
    for (const auto& [region, invariant] : collectWithVariance(type))
    {
        result.push_back(region);
    }
    return result;
}

namespace
{

Region* mapped(const RegionMap& regions, Region* region)
{
    const auto found = regions.find(region);
    return found == regions.end() ? region : found->second;
}

}

TypePtr substitute(const TypePtr& type, const RegionMap& regions, const TypeMap* types)
{
    if (!type)
    {
        return type;
    }
    switch (type->kind)
    {
    case TypeKind::TypeParameter:
        if (types != nullptr)
        {
            if (const auto found = types->find(nameKey(type->name)); found != types->end())
            {
                return found->second;
            }
        }
        return type;
    case TypeKind::Reference:
        return referenceType(
            type->mutableAccess, mapped(regions, type->region), substitute(type->target, regions, types));
    case TypeKind::Slice:
        return sliceType(
            type->mutableAccess, mapped(regions, type->region), substitute(type->target, regions, types), type->string);
    case TypeKind::Array:
        return arrayType(substitute(type->target, regions, types), type->length);
    case TypeKind::Optional:
        return optionalType(substitute(type->target, regions, types));
    case TypeKind::Tuple:
    {
        std::vector<TypePtr> items;
        for (const TypePtr& item : type->items)
        {
            items.push_back(substitute(item, regions, types));
        }
        return tupleType(std::move(items));
    }
    case TypeKind::Composite:
    {
        std::vector<TypePtr> items;
        for (const TypePtr& item : type->items)
        {
            items.push_back(substitute(item, regions, types));
        }
        std::vector<Region*> replaced;
        for (Region* region : type->regions)
        {
            replaced.push_back(mapped(regions, region));
        }
        return compositeType(type->decl, std::move(items), std::move(replaced));
    }
    case TypeKind::Arena:
        return arenaType(mapped(regions, type->region));
    case TypeKind::Function:
    {
        std::vector<TypePtr> parameters;
        for (const TypePtr& parameter : type->items)
        {
            parameters.push_back(substitute(parameter, regions, types));
        }
        std::vector<Region*> captured;
        for (Region* region : type->regions)
        {
            captured.push_back(mapped(regions, region));
        }
        return functionType(
            type->name, std::move(parameters), substitute(type->target, regions, types), std::move(captured));
    }
    default:
        return type;
    }
}

TypeMap typeSubstitution(const TypePtr& composite)
{
    TypeMap result;
    const TypeDecl& decl = *composite->decl;
    for (size_t index = 0; index < decl.typeParameters.size() && index < composite->items.size(); ++index)
    {
        result[nameKey(decl.typeParameters[index])] = composite->items[index];
    }
    return result;
}

RegionMap regionSubstitution(const TypePtr& composite)
{
    RegionMap result;
    const TypeDecl& decl = *composite->decl;
    for (size_t index = 0; index < decl.regionParameters.size() && index < composite->regions.size(); ++index)
    {
        result[decl.regionParameters[index]] = composite->regions[index];
    }
    return result;
}

TypePtr fieldOf(const TypePtr& composite, const std::string& name)
{
    const TypePtr* field = composite->decl->fields.find(nameKey(name));
    if (field == nullptr)
    {
        return nullptr;
    }
    const TypeMap types = typeSubstitution(composite);
    return substitute(*field, regionSubstitution(composite), &types);
}

std::optional<VariantFields> variantOf(const TypePtr& composite, const std::string& name)
{
    const VariantFields* variant = composite->decl->variants.find(nameKey(name));
    if (variant == nullptr)
    {
        return std::nullopt;
    }
    const RegionMap regions = regionSubstitution(composite);
    const TypeMap types = typeSubstitution(composite);
    VariantFields result;
    for (const auto& [label, field] : *variant)
    {
        result.emplace_back(label, substitute(field, regions, &types));
    }
    return result;
}

bool capsule(const TypeDecl* decl)
{
    return decl != nullptr && decl->capsule;
}

Region* capsuleRegion(const TypePtr& type)
{
    if (type && type->kind == TypeKind::Composite && capsule(type->decl) && !type->regions.empty())
    {
        return type->regions.front();
    }
    return nullptr;
}

std::vector<TypePtr> compositesIn(const TypePtr& type, int depth)
{
    std::vector<TypePtr> result;
    if (depth > 8 || !type)
    {
        return result;
    }
    const auto append = [&result](const std::vector<TypePtr>& more)
    { result.insert(result.end(), more.begin(), more.end()); };
    switch (type->kind)
    {
    case TypeKind::Composite:
        result.push_back(type);
        for (const TypePtr& argument : type->items)
        {
            append(compositesIn(argument, depth + 1));
        }
        break;
    case TypeKind::Optional:
    case TypeKind::Array:
        append(compositesIn(type->target, depth + 1));
        break;
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            append(compositesIn(item, depth + 1));
        }
        break;
    default:
        break;
    }
    return result;
}

std::vector<Region*> capsuleRegions(const TypePtr& type, int depth)
{
    std::vector<Region*> result;
    if (depth > 8 || !type)
    {
        return result;
    }
    const auto append = [&result](const std::vector<Region*>& more)
    { result.insert(result.end(), more.begin(), more.end()); };
    switch (type->kind)
    {
    case TypeKind::Composite:
        if (Region* own = capsuleRegion(type))
        {
            result.push_back(own);
        }
        for (const TypePtr& argument : type->items)
        {
            append(capsuleRegions(argument, depth + 1));
        }
        break;
    case TypeKind::Optional:
    case TypeKind::Array:
        append(capsuleRegions(type->target, depth + 1));
        break;
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            append(capsuleRegions(item, depth + 1));
        }
        break;
    default:
        break;
    }
    return result;
}

namespace
{

std::vector<TypePtr> partsOf(const TypePtr& composite)
{
    std::vector<TypePtr> parts;
    for (const auto& [name, field] : composite->decl->fields)
    {
        parts.push_back(fieldOf(composite, name));
    }
    for (const auto& [name, fields] : composite->decl->variants)
    {
        if (const std::optional<VariantFields> variant = variantOf(composite, name))
        {
            for (const auto& [label, field] : *variant)
            {
                parts.push_back(field);
            }
        }
    }
    return parts;
}

}

bool containsCapsule(const TypePtr& type, int depth)
{
    if (depth > 8 || !type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Composite:
        if (capsule(type->decl))
        {
            return true;
        }
        for (const TypePtr& part : partsOf(type))
        {
            if (part && !part->is(TypeKind::Reference) && !part->is(TypeKind::Slice)
                && containsCapsule(part, depth + 1))
            {
                return true;
            }
        }
        return false;
    case TypeKind::Optional:
    case TypeKind::Array:
        return containsCapsule(type->target, depth + 1);
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            if (containsCapsule(item, depth + 1))
            {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

TypePtr replaceCapsules(const TypePtr& type, const std::function<Region*(const TypePtr&)>& create, int depth)
{
    if (depth > 8 || !type)
    {
        return type;
    }
    switch (type->kind)
    {
    case TypeKind::Composite:
    {
        std::vector<Region*> regions = type->regions;
        if (capsuleRegion(type) != nullptr)
        {
            regions[0] = create(type);
        }
        std::vector<TypePtr> items;
        for (const TypePtr& argument : type->items)
        {
            items.push_back(replaceCapsules(argument, create, depth + 1));
        }
        return compositeType(type->decl, std::move(items), std::move(regions));
    }
    case TypeKind::Optional:
        return optionalType(replaceCapsules(type->target, create, depth + 1));
    case TypeKind::Tuple:
    {
        std::vector<TypePtr> items;
        for (const TypePtr& item : type->items)
        {
            items.push_back(replaceCapsules(item, create, depth + 1));
        }
        return tupleType(std::move(items));
    }
    case TypeKind::Array:
        return arrayType(replaceCapsules(type->target, create, depth + 1), type->length);
    default:
        return type;
    }
}

bool linear(const TypePtr& type)
{
    if (!type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::RegValue:
        return true;
    case TypeKind::Composite:
    {
        if (type->decl->linearExplicit)
        {
            return true;
        }
        for (const auto& [name, field] : type->decl->fields)
        {
            if (linear(fieldOf(type, name)))
            {
                return true;
            }
        }
        for (const auto& [name, fields] : type->decl->variants)
        {
            for (const auto& [label, field] : variantOf(type, name).value_or(VariantFields{}))
            {
                if (linear(field))
                {
                    return true;
                }
            }
        }
        return false;
    }
    case TypeKind::Optional:
    case TypeKind::Array:
        return linear(type->target);
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            if (linear(item))
            {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

bool pinned(const TypePtr& type, int depth)
{
    if (depth > 8 || !type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Composite:
    {
        if (type->decl->pinnedExplicit)
        {
            return true;
        }
        for (const auto& [name, field] : type->decl->fields)
        {
            if (pinned(fieldOf(type, name), depth + 1))
            {
                return true;
            }
        }
        for (const auto& [name, fields] : type->decl->variants)
        {
            for (const auto& [label, field] : variantOf(type, name).value_or(VariantFields{}))
            {
                if (pinned(field, depth + 1))
                {
                    return true;
                }
            }
        }
        return false;
    }
    case TypeKind::Optional:
    case TypeKind::Array:
        return pinned(type->target, depth + 1);
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            if (pinned(item, depth + 1))
            {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

bool containsMutable(const TypePtr& type, int depth)
{
    if (depth > 8 || !type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Reference:
    case TypeKind::Slice:
        return type->mutableAccess || containsMutable(type->target, depth + 1);
    case TypeKind::Arena:
        return true;
    case TypeKind::Composite:
    {
        for (const auto& [name, field] : type->decl->fields)
        {
            if (containsMutable(fieldOf(type, name), depth + 1))
            {
                return true;
            }
        }
        for (const auto& [name, fields] : type->decl->variants)
        {
            for (const auto& [label, field] : variantOf(type, name).value_or(VariantFields{}))
            {
                if (containsMutable(field, depth + 1))
                {
                    return true;
                }
            }
        }
        return false;
    }
    case TypeKind::Optional:
    case TypeKind::Array:
        return containsMutable(type->target, depth + 1);
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            if (containsMutable(item, depth + 1))
            {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

bool containsArena(const TypePtr& type, int depth, bool onlyMutable)
{
    if (depth > 8 || !type)
    {
        return false;
    }
    switch (type->kind)
    {
    case TypeKind::Arena:
        return true;
    case TypeKind::Reference:
    case TypeKind::Slice:
        if (onlyMutable && !type->mutableAccess)
        {
            return false;
        }
        return containsArena(type->target, depth + 1, onlyMutable);
    case TypeKind::Composite:
        for (const auto& [name, field] : type->decl->fields)
        {
            if (containsArena(fieldOf(type, name), depth + 1, onlyMutable))
            {
                return true;
            }
        }
        return false;
    case TypeKind::Optional:
        return containsArena(type->target, depth + 1, onlyMutable);
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            if (containsArena(item, depth + 1, onlyMutable))
            {
                return true;
            }
        }
        return false;
    case TypeKind::Array:
        return containsArena(type->target, depth + 1, false);
    default:
        return false;
    }
}

std::vector<Region*> mutableRegions(const TypePtr& type, int depth)
{
    std::vector<Region*> result;
    if (depth > 8 || !type)
    {
        return result;
    }
    const auto append = [&result](const std::vector<Region*>& more)
    { result.insert(result.end(), more.begin(), more.end()); };
    switch (type->kind)
    {
    case TypeKind::Reference:
    case TypeKind::Slice:
        if (type->mutableAccess)
        {
            result.push_back(type->region);
            append(mutableRegions(type->target, depth + 1));
        }
        break;
    case TypeKind::Composite:
        for (const auto& [name, field] : type->decl->fields)
        {
            append(mutableRegions(fieldOf(type, name), depth + 1));
        }
        break;
    case TypeKind::Optional:
        append(mutableRegions(type->target, depth + 1));
        break;
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            append(mutableRegions(item, depth + 1));
        }
        break;
    default:
        break;
    }
    return result;
}

namespace
{

std::string regionRepr(const Region* region)
{
    static const char* const KINDS[] = {
        "переменная", "статич", "задача", "параметр", "капсула", "сигнатура", "блок", "значение", "заём", "объект"};
    return std::string(KINDS[static_cast<size_t>(region->kind)]) + ":" + region->name + "#"
        + std::to_string(region->number);
}

std::string repr(const TypePtr& type)
{
    if (!type)
    {
        return "None";
    }
    switch (type->kind)
    {
    case TypeKind::Simple:
        return type->name;
    case TypeKind::Unknown:
        return "?" + type->name;
    case TypeKind::TypeParameter:
        return "'" + type->name;
    case TypeKind::Reference:
        return "&" + regionRepr(type->region) + (type->mutableAccess ? " изм" : "") + " " + repr(type->target);
    case TypeKind::Arena:
        return "Арена(" + regionRepr(type->region) + ")";
    case TypeKind::RegValue:
        return "Рег(" + regionRepr(type->region) + ")";
    case TypeKind::TypeValue:
        return "тип:" + repr(type->target);
    default:
        return show(type);
    }
}

}

std::string show(const TypePtr& type)
{
    if (!type)
    {
        return "None";
    }
    const auto join = [](const std::vector<TypePtr>& items)
    {
        std::string result;
        for (size_t index = 0; index < items.size(); ++index)
        {
            result += (index == 0 ? "" : ", ") + show(items[index]);
        }
        return result;
    };
    switch (type->kind)
    {
    case TypeKind::Simple:
        return type->name;
    case TypeKind::Slice:
        if (type->string)
        {
            return "стр";
        }
        return "[]" + std::string(type->mutableAccess ? "изм " : "") + show(type->target);
    case TypeKind::Reference:
        return "&" + std::string(type->mutableAccess ? "изм " : "") + show(type->target);
    case TypeKind::Optional:
        return "?" + show(type->target);
    case TypeKind::Array:
    {
        std::string length = "_";
        if (type->length != nullptr)
        {
            length = "Узел(" + kindText(type->length->kind) + " " + std::to_string(type->length->line) + ":"
                + std::to_string(type->length->column) + ")";
        }
        return "[" + length + "]" + show(type->target);
    }
    case TypeKind::Tuple:
        return "(" + join(type->items) + ")";
    case TypeKind::Composite:
        if (!type->items.empty())
        {
            return type->decl->name + "(" + join(type->items) + ")";
        }
        return type->decl->name;
    case TypeKind::RegValue:
        return "память.Рег";
    case TypeKind::Unknown:
    case TypeKind::TypeParameter:
    case TypeKind::Arena:
    case TypeKind::TypeValue:
        return repr(type);
    case TypeKind::Function:
    {
        std::string parameters;
        for (const TypePtr& parameter : type->items)
        {
            parameters += (parameters.empty() ? "" : ", ") + repr(parameter);
        }
        return "функ[" + type->name + "](" + parameters + ") -> " + repr(type->target);
    }
    default:
        return type->name;
    }
}

}
