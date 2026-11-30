#include "sema/memory/program.hpp"

#include "sema/naming.hpp"
#include "sema/program.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"
#include "syntax/parser.hpp"

#include <algorithm>

namespace splav::memory
{

namespace
{

const std::set<std::string> SIMPLE_NAMES = {
    "ц8",
    "ц16",
    "ц32",
    "ц64",
    "ц128",
    "н8",
    "н16",
    "н32",
    "н64",
    "н128",
    "в16",
    "в32",
    "в64",
    "разм",
    "смещ",
    "бул",
    "сим",
    "пусто",
    "никогда",
    "тип",
    "компил_цел",
    "компил_вещ",
};

constexpr std::string_view PRELUDE = "ядро.прелюдия";
constexpr std::string_view MEMORY = "ядро.память";

std::set<std::string> attributeNames(const Node* item)
{
    std::set<std::string> names;
    for (const Node* attribute : item->attributes)
    {
        names.insert(attribute->name.value_or(""));
    }
    return names;
}

void forEachChild(const Node* node, const std::function<void(const Node*)>& visit)
{
    for (const Node* child :
        {node->value, node->type, node->left, node->right, node->object, node->function, node->operand, node->condition,
            node->then, node->otherwise, node->source, node->pattern, node->body, node->guard, node->from, node->to,
            node->index, node->result, node->length, node->device, node->signature, node->trait})
    {
        if (child != nullptr)
        {
            visit(child);
        }
    }
    for (const std::vector<const Node*>* list : {&node->items, &node->attributes, &node->ownerParameters})
    {
        for (const Node* child : *list)
        {
            if (child != nullptr)
            {
                visit(child);
            }
        }
    }
    for (const std::vector<Labeled>* list : {&node->labeled, &node->named})
    {
        for (const Labeled& entry : *list)
        {
            if (entry.value != nullptr)
            {
                visit(entry.value);
            }
        }
    }
}

}

std::string Program::say(std::string_view russian, std::string_view english) const
{
    return std::string(language == Language::English ? english : russian);
}

bool Program::english() const
{
    return language == Language::English;
}

bool isSimpleName(const std::string& name)
{
    return SIMPLE_NAMES.contains(name);
}

bool TypeDecl::invariantRegion(size_t index) const
{
    return invariantRegions.contains(index);
}

bool TypeDecl::invariantType(size_t index) const
{
    return invariantTypes.contains(index);
}

bool FunctionDecl::method() const
{
    return !parameters.empty()
        && (parameters.front().form == "сам" || parameters.front().form == "&сам"
            || parameters.front().form == "&изм сам");
}

std::string FunctionDecl::fullName() const
{
    if (owner != nullptr)
    {
        return owner->name + "." + name;
    }
    if (builtinOwner)
    {
        return *builtinOwner + "." + name;
    }
    return name;
}

Program::Program(splav::Program& semaProgram, std::optional<std::filesystem::path> snapshots)
    : sema(semaProgram), snapshotRoot(std::move(snapshots))
{
    prelude = load(std::string(PRELUDE));
}

Unit* Program::unitNamed(const std::string& name)
{
    Unit** found = units.find(name);
    return found == nullptr ? nullptr : *found;
}

FunctionDecl& Program::cloneFunction(const FunctionDecl& original)
{
    FunctionDecl& copy = functionStore.emplace_back();
    copy.name = original.name;
    copy.unit = original.unit;
    copy.node = original.node;
    copy.signature = original.signature;
    copy.owner = original.owner;
    copy.builtinOwner = original.builtinOwner;
    copy.ownerParameters = original.ownerParameters;
    copy.parameters = original.parameters;
    copy.comptime = original.comptime;
    copy.requiresRegion = original.requiresRegion;
    copy.result = original.result;
    copy.body = original.body;
    copy.attributes = original.attributes;
    copy.builtin = original.builtin;
    copy.signatureRegions = original.signatureRegions;
    copy.context = original.context;
    copy.contract = original.contract;
    copy.headerReady = true;
    copy.closure = original.closure;
    return copy;
}

Node& Program::synthesize()
{
    return syntheticNodes.emplace_back();
}

Unit* Program::load(const std::string& name)
{
    if (Unit* existing = unitNamed(name))
    {
        return existing;
    }
    splav::Module* module = sema.find(name);
    if (module == nullptr || !module->root)
    {
        throw ProgramError{"нет модуля " + name};
    }
    return loadSource(name, module->source, module);
}

Unit* Program::loadModule(splav::Module& module)
{
    if (Unit* existing = unitNamed(module.name))
    {
        return existing;
    }
    return loadSource(module.name, module.source, &module);
}

Unit* Program::loadSource(const std::string& name, const std::string& source, splav::Module* module)
{
    Unit& unit = unitStore.emplace_back();
    unit.name = name;
    unit.source = source;
    unit.sema = module;
    if (module != nullptr)
    {
        unit.green = module->root;
    }
    else
    {
        unit.green = parse(unit.source, ParseMode::Module).root;
    }
    unit.tree = std::make_unique<Tree>(unit.source, *unit.green);
    units.set(name, &unit);
    order.push_back(&unit);
    collectDeclarations(unit);
    for (const Node* item : unit.tree->root()->items)
    {
        if (item->kind == Kind::Import)
        {
            std::string path;
            for (const std::string& part : item->path)
            {
                path += (path.empty() ? "" : ".") + part;
            }
            Unit* target = load(path);
            unit.imports.set(nameKey(item->alias.value_or(item->path.back())), target);
        }
        else if (item->kind == Kind::Include)
        {
            std::string header = item->text;
            header.erase(std::remove(header.begin(), header.end(), '"'), header.end());
            const std::string key = "вставка " + header;
            Unit* target = unitNamed(key);
            if (target == nullptr)
            {
                if (!snapshotRoot)
                {
                    throw ProgramError{"нет снимка " + header};
                }
                const std::filesystem::path headerPath = pathFromUtf8(header);
                const std::filesystem::path snapshot =
                    *snapshotRoot / (headerPath.stem().native() + pathFromUtf8(".спл").native());
                const std::optional<std::string> text = readFile(snapshot);
                if (!text)
                {
                    throw ProgramError{"нет снимка " + header};
                }
                target = loadSource(key, *text, nullptr);
            }
            const std::string alias = item->alias.value_or(utf8FromPath(pathFromUtf8(header).stem()));
            unit.imports.set(nameKey(alias), target);
            pin(*target, item);
        }
    }
    return &unit;
}

void Program::pin(Unit& unit, const Node* item)
{
    for (const Node* attribute : item->attributes)
    {
        if (attribute->name != "Закреплённый")
        {
            continue;
        }
        for (const Labeled& argument : attribute->labeled)
        {
            const std::string name = argument.value != nullptr && argument.value->name ? *argument.value->name : "";
            TypeDecl** decl = unit.types.find(nameKey(name));
            if (decl == nullptr)
            {
                throw ProgramError{"в " + item->text + " нет типа " + name};
            }
            (*decl)->pinnedExplicit = true;
        }
    }
}

void Program::collectDeclarations(Unit& unit)
{
    for (const Node* item : unit.tree->root()->items)
    {
        const std::set<std::string> attributes = attributeNames(item);
        if (item->kind == Kind::Struct || item->kind == Kind::Set || item->kind == Kind::Enum)
        {
            TypeDecl& decl = typeStore.emplace_back();
            decl.name = *item->name;
            decl.kind = item->kind == Kind::Struct ? "структ" : item->kind == Kind::Set ? "набор" : "переч";
            decl.unit = &unit;
            decl.node = item;
            decl.linearExplicit = attributes.contains("Линейный");
            decl.pinnedExplicit = attributes.contains("Закреплённый");
            decl.frame = attributes.contains("Кадровый");
            decl.builtin = attributes.contains("Встроено");
            for (const Node* parameter : item->ownerParameters)
            {
                decl.typeParameters.push_back(parameter->name.value_or(""));
            }
            unit.types.set(nameKey(decl.name), &decl);
        }
        else if (item->kind == Kind::Function && typeFromFunction(unit, item))
        {
            continue;
        }
        else if (item->kind == Kind::Function)
        {
            FunctionDecl& function = functionStore.emplace_back();
            function.name = item->signature->name.value_or("");
            function.unit = &unit;
            function.node = item;
            function.signature = item->signature;
            function.body = item->body;
            function.attributes = attributes;
            function.builtin = attributes.contains("Встроено") || item->body == nullptr;
            function.result = voidType();
            unit.functionList.push_back(&function);
            if (item->signature->owner)
            {
                unit.methods.at(nameKey(*item->signature->owner)).set(nameKey(function.name), &function);
            }
            else
            {
                unit.functions.set(nameKey(function.name), &function);
            }
        }
        else if (item->kind == Kind::Const)
        {
            Constant& constant = constantStore.emplace_back();
            constant.name = *item->name;
            constant.unit = &unit;
            constant.node = item;
            unit.constants.set(nameKey(constant.name), &constant);
        }
        else if (item->kind == Kind::Trait)
        {
            unit.traits.set(nameKey(*item->name), item);
        }
    }
}

bool Program::typeFromFunction(Unit& unit, const Node* item)
{
    const Node* signature = item->signature;
    const Node* result = signature->result;
    if (signature->owner || result == nullptr || result->kind != Kind::Name || result->name != "тип"
        || item->body == nullptr)
    {
        return false;
    }
    const std::vector<const Node*>& statements = item->body->items;
    if (statements.size() != 1 || statements[0]->kind != Kind::Return || statements[0]->value == nullptr)
    {
        return false;
    }
    const Node* value = statements[0]->value;
    if (value->kind != Kind::StructType && value->kind != Kind::SetType && value->kind != Kind::EnumType)
    {
        return false;
    }
    for (const Node* parameter : signature->items)
    {
        if (!parameter->comptime)
        {
            return false;
        }
    }
    Node& node = syntheticNodes.emplace_back();
    node.kind = value->kind == Kind::StructType ? Kind::Struct : value->kind == Kind::SetType ? Kind::Set : Kind::Enum;
    node.first = value->first;
    node.firstEnd = value->firstEnd;
    node.last = value->first;
    node.lastStart = value->first;
    node.line = value->line;
    node.column = value->column;
    node.name = signature->name;
    node.nameToken = signature->nameToken;
    node.ownerParameters = signature->items;
    node.items = value->items;
    node.open = item->open;
    TypeDecl& decl = typeStore.emplace_back();
    decl.name = signature->name.value_or("");
    decl.kind = node.kind == Kind::Struct ? "структ" : node.kind == Kind::Set ? "набор" : "переч";
    decl.unit = &unit;
    decl.node = &node;
    decl.syntheticNode = true;
    for (const Node* parameter : signature->items)
    {
        decl.typeParameters.push_back(parameter->name.value_or(""));
    }
    unit.types.set(nameKey(decl.name), &decl);
    return true;
}

void Program::prepare()
{
    std::vector<TypeDecl*> decls;
    std::set<const TypeDecl*> seen;
    for (Unit* unit : order)
    {
        for (auto& [key, decl] : unit->types)
        {
            const Ordered<FunctionDecl*>* methods = unit->methods.find(nameKey(decl->name));
            decl->methods = methods != nullptr ? *methods : Ordered<FunctionDecl*>{};
            if (seen.insert(decl).second)
            {
                decls.push_back(decl);
            }
        }
    }
    for (TypeDecl* decl : decls)
    {
        decl->capsule = regionFieldOf(*decl).has_value();
        for (const Node* node : fieldTypeNodes(*decl))
        {
            collectLabels(node, decl->labelNames);
        }
    }
    std::unordered_map<const TypeDecl*, bool> has;
    for (TypeDecl* decl : decls)
    {
        has[decl] = false;
    }
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (TypeDecl* decl : decls)
        {
            if (has[decl])
            {
                continue;
            }
            if (fieldsHaveRegions(*decl, has))
            {
                has[decl] = true;
                changed = true;
            }
        }
    }
    for (TypeDecl* decl : decls)
    {
        std::vector<Region*> parameters;
        if (has[decl] || !decl->labelNames.empty())
        {
            parameters.push_back(regions.make(RegionKind::Parameter, "объект"));
        }
        for (const std::string& label : decl->labelNames)
        {
            Region* region = regions.make(RegionKind::Parameter, label);
            decl->labels.set(nameKey(label), region);
            parameters.push_back(region);
        }
        decl->regionParameters = parameters;
    }
    for (TypeDecl* decl : decls)
    {
        resolveFields(*decl);
    }
    computeVariance(decls);
}

std::optional<std::string> Program::regionFieldOf(const TypeDecl& decl)
{
    if (decl.kind == "переч" || decl.node == nullptr)
    {
        return std::nullopt;
    }
    for (const Node* field : decl.node->items)
    {
        const Node* node = field->type;
        if (node == nullptr)
        {
            continue;
        }
        TypeDecl* target = nullptr;
        if (node->kind == Kind::Name)
        {
            target = typeByName(decl.unit, *node->name);
        }
        else if (node->kind == Kind::Member)
        {
            target = typeByPath(decl.unit, node);
        }
        if (target != nullptr && target->name == "Рег" && target->unit->name == MEMORY)
        {
            return field->name;
        }
    }
    return std::nullopt;
}

std::vector<const Node*> Program::fieldTypeNodes(const TypeDecl& decl)
{
    std::vector<const Node*> result;
    if (decl.kind == "переч")
    {
        for (const Node* variant : decl.node->items)
        {
            for (const Labeled& field : variant->labeled)
            {
                result.push_back(field.value);
            }
        }
        return result;
    }
    for (const Node* field : decl.node->items)
    {
        result.push_back(field->type);
    }
    return result;
}

void Program::collectLabels(const Node* node, std::set<std::string>& labels)
{
    if (node == nullptr)
    {
        return;
    }
    if (node->kind == Kind::Reference && node->label)
    {
        labels.insert(*node->label);
    }
    forEachChild(node, [&](const Node* child) { collectLabels(child, labels); });
}

bool Program::fieldsHaveRegions(const TypeDecl& decl, const std::unordered_map<const TypeDecl*, bool>& has)
{
    const std::set<std::string> parameters(decl.typeParameters.begin(), decl.typeParameters.end());
    for (const Node* node : fieldTypeNodes(decl))
    {
        if (nodeHasRegions(node, decl.unit, has, parameters))
        {
            return true;
        }
    }
    return false;
}

bool Program::nodeHasRegions(const Node* node, Unit* unit, const std::unordered_map<const TypeDecl*, bool>& has,
    const std::set<std::string>& parameters)
{
    if (node == nullptr)
    {
        return false;
    }
    const auto declHas = [&has](const TypeDecl* decl)
    {
        if (decl->capsule)
        {
            return !decl->labelNames.empty();
        }
        const auto found = has.find(decl);
        return found != has.end() && found->second;
    };
    switch (node->kind)
    {
    case Kind::Reference:
    case Kind::SliceType:
    case Kind::SentinelSlice:
        return true;
    case Kind::Name:
    {
        const std::string& name = *node->name;
        if (name == "стр")
        {
            return true;
        }
        if (parameters.contains(name) || isSimpleName(name))
        {
            return false;
        }
        const TypeDecl* decl = typeByName(unit, name);
        return decl != nullptr && declHas(decl);
    }
    case Kind::Member:
    {
        const TypeDecl* decl = typeByPath(unit, node);
        return decl != nullptr && declHas(decl);
    }
    case Kind::Call:
        if (nodeHasRegions(node->function, unit, has, parameters))
        {
            return true;
        }
        for (const Node* argument : node->items)
        {
            if (nodeHasRegions(argument, unit, has, parameters))
            {
                return true;
            }
        }
        return false;
    case Kind::OptionalType:
    case Kind::ArrayType:
    case Kind::DynType:
        return nodeHasRegions(node->operand, unit, has, parameters);
    case Kind::Paren:
        return nodeHasRegions(node->value, unit, has, parameters);
    case Kind::Tuple:
        for (const Node* item : node->items)
        {
            if (nodeHasRegions(item, unit, has, parameters))
            {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

TypeDecl* Program::typeByName(Unit* unit, const std::string& name)
{
    const std::string key = nameKey(name);
    if (TypeDecl** decl = unit->types.find(key))
    {
        return *decl;
    }
    if (prelude != nullptr)
    {
        if (TypeDecl** decl = prelude->types.find(key))
        {
            return *decl;
        }
    }
    if (Constant** constant = unit->constants.find(key))
    {
        const TypePtr alias = constantAsType(**constant);
        if (alias && alias->kind == TypeKind::Composite)
        {
            return const_cast<TypeDecl*>(alias->decl);
        }
    }
    return nullptr;
}

TypeDecl* Program::typeByPath(Unit* unit, const Node* node)
{
    if (node->kind == Kind::Member && node->object->kind == Kind::Name)
    {
        if (Unit** target = unit->imports.find(nameKey(*node->object->name)))
        {
            return typeByName(*target, *node->name);
        }
    }
    return nullptr;
}

void Program::checkFrameField(const TypeDecl& decl, const Node* field, const TypePtr& type)
{
    if (decl.frame)
    {
        return;
    }
    for (const TypePtr& composite : compositesIn(type))
    {
        if (composite->decl != nullptr && composite->decl->frame)
        {
            declarationErrors.push_back(DeclarationError{decl.unit, siteOf(field), 402,
                "`" + decl.name + say("` держит `[Кадровый]`-тип `", "` holds `[Кадровый]` type `")
                    + composite->decl->name
                    + say("`: кадровое значение живёт только в кадре — в привязках и полях `[Кадровый]`-структур",
                        "`: a frame value lives only in the frame — in bindings and fields of `[Кадровый]` structs"),
                {}, {}});
            return;
        }
    }
}

void Program::resolveFields(TypeDecl& decl)
{
    TypeScope scope{decl.unit, {}, nullptr};
    for (const std::string& parameter : decl.typeParameters)
    {
        scope.parameters[nameKey(parameter)] = typeParameter(parameter);
    }
    Region* object = decl.regionParameters.empty() ? nullptr : decl.regionParameters.front();
    Region* staticRegion = regions.staticRegion();
    const RegionFor regionFor = [&decl, object, staticRegion](
                                    const std::string&, const std::optional<std::string>& label, Site) -> Region*
    {
        if (label)
        {
            if (Region** found = decl.labels.find(nameKey(*label)))
            {
                return *found;
            }
        }
        return object != nullptr ? object : staticRegion;
    };
    if (decl.kind == "переч")
    {
        for (const Node* variant : decl.node->items)
        {
            VariantFields fields;
            for (const Labeled& field : variant->labeled)
            {
                fields.emplace_back(field.label, resolveType(field.value, scope, regionFor, true));
            }
            decl.variants.set(nameKey(*variant->name), fields);
            for (size_t index = 0; index < fields.size(); ++index)
            {
                checkFrameField(decl, variant->labeled[index].value, fields[index].second);
            }
        }
        return;
    }
    std::vector<const Node*> regionFields;
    for (const Node* field : decl.node->items)
    {
        const std::string key = nameKey(*field->name);
        const TypePtr type = resolveType(field->type, scope, regionFor, true);
        decl.fields.set(key, type);
        checkFrameField(decl, field, type);
        if (field->open)
        {
            decl.openFields.insert(key);
        }
        if (type->kind == TypeKind::RegValue)
        {
            regionFields.push_back(field);
        }
    }
    if (!regionFields.empty())
    {
        decl.regionField = *regionFields.front()->name;
    }
    for (size_t index = 1; index < regionFields.size(); ++index)
    {
        const Node* extra = regionFields[index];
        declarationErrors.push_back(DeclarationError{decl.unit, siteOf(extra), 417,
            say("в капсуле `", "capsule `") + decl.name
                + say("` второе поле `Рег`: регион капсулы задаёт ровно одно",
                    "` has a second `Рег` field: exactly one sets the capsule region"),
            {{siteOf(regionFields.front()),
                say("регион капсулы — поле `", "the capsule region is field `") + *regionFields.front()->name + "`"}},
            *extra->name});
    }
}

void Program::varianceWalk(const TypePtr& type, bool invariant, std::vector<std::pair<const Type*, bool>>& parameters,
    std::vector<std::pair<Region*, bool>>& found)
{
    if (!type)
    {
        return;
    }
    switch (type->kind)
    {
    case TypeKind::TypeParameter:
        parameters.emplace_back(type.get(), invariant);
        return;
    case TypeKind::Reference:
    case TypeKind::Slice:
        found.emplace_back(type->region, invariant);
        varianceWalk(type->target, type->mutableAccess ? true : invariant, parameters, found);
        return;
    case TypeKind::Arena:
        found.emplace_back(type->region, true);
        return;
    case TypeKind::Optional:
    case TypeKind::Array:
        varianceWalk(type->target, invariant, parameters, found);
        return;
    case TypeKind::Tuple:
        for (const TypePtr& item : type->items)
        {
            varianceWalk(item, invariant, parameters, found);
        }
        return;
    case TypeKind::Composite:
        for (size_t index = 0; index < type->regions.size(); ++index)
        {
            found.emplace_back(type->regions[index], type->decl->invariantRegion(index) ? true : invariant);
        }
        for (size_t index = 0; index < type->items.size(); ++index)
        {
            varianceWalk(type->items[index], type->decl->invariantType(index) ? true : invariant, parameters, found);
        }
        return;
    case TypeKind::Function:
        for (Region* region : type->regions)
        {
            found.emplace_back(region, invariant);
        }
        return;
    default:
        return;
    }
}

void Program::computeVariance(const std::vector<TypeDecl*>& decls)
{
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (TypeDecl* decl : decls)
        {
            std::vector<TypePtr> templates;
            for (const auto& [name, field] : decl->fields)
            {
                templates.push_back(field);
            }
            for (const auto& [name, fields] : decl->variants)
            {
                for (const auto& [label, field] : fields)
                {
                    templates.push_back(field);
                }
            }
            for (const TypePtr& pattern : templates)
            {
                std::vector<std::pair<const Type*, bool>> parameters;
                std::vector<std::pair<Region*, bool>> found;
                varianceWalk(pattern, false, parameters, found);
                for (const auto& [region, invariant] : found)
                {
                    const auto position =
                        std::find(decl->regionParameters.begin(), decl->regionParameters.end(), region);
                    if (invariant && position != decl->regionParameters.end())
                    {
                        const auto index = static_cast<size_t>(position - decl->regionParameters.begin());
                        if (decl->invariantRegions.insert(index).second)
                        {
                            changed = true;
                        }
                    }
                }
                for (const auto& [parameter, invariant] : parameters)
                {
                    const auto position =
                        std::find(decl->typeParameters.begin(), decl->typeParameters.end(), parameter->name);
                    if (invariant && position != decl->typeParameters.end())
                    {
                        const auto index = static_cast<size_t>(position - decl->typeParameters.begin());
                        if (decl->invariantTypes.insert(index).second)
                        {
                            changed = true;
                        }
                    }
                }
            }
        }
    }
}

TypePtr Program::constantAsType(Constant& constant)
{
    if (constant.alias || constant.inProgress)
    {
        return constant.alias;
    }
    const Node* node = constant.node->value;
    if (constant.node->type == nullptr && node != nullptr && looksLikeType(node, constant.unit))
    {
        constant.inProgress = true;
        Region* staticRegion = regions.staticRegion();
        try
        {
            constant.alias = resolveType(node, TypeScope{constant.unit, {}, nullptr},
                [staticRegion](const std::string&, const std::optional<std::string>&, Site) { return staticRegion; });
        }
        catch (const ProgramError&)
        {
            constant.alias = nullptr;
        }
        constant.inProgress = false;
    }
    return constant.alias;
}

bool Program::looksLikeType(const Node* node, Unit* unit)
{
    switch (node->kind)
    {
    case Kind::Call:
        return looksLikeType(node->function, unit);
    case Kind::Name:
    {
        const std::string& name = *node->name;
        if (name == "Вектор" || isSimpleName(name))
        {
            return true;
        }
        if (typeByName(unit, name) != nullptr)
        {
            return true;
        }
        Constant** constant = unit->constants.find(nameKey(name));
        return constant != nullptr && constantAsType(**constant) != nullptr;
    }
    case Kind::Member:
        return typeByPath(unit, node) != nullptr;
    case Kind::OptionalType:
    case Kind::RawPointer:
    case Kind::SentinelPointer:
    case Kind::ArrayType:
    case Kind::SliceType:
    case Kind::SentinelSlice:
    case Kind::FunctionType:
        return true;
    default:
        return false;
    }
}

TypePtr Program::resolveType(
    const Node* node, const TypeScope& scope, const RegionFor& regionFor, bool field, const std::string& role)
{
    if (node == nullptr)
    {
        throw ProgramError{"нет типа"};
    }
    switch (node->kind)
    {
    case Kind::Paren:
        return resolveType(node->value, scope, regionFor, field, role);
    case Kind::Name:
        return typeByNameNode(node, scope, {}, regionFor, field);
    case Kind::Member:
        return typeByMember(node, scope, {}, regionFor, field);
    case Kind::Call:
        if (node->function->kind == Kind::Name)
        {
            return typeByNameNode(node->function, scope, node->items, regionFor, field);
        }
        if (node->function->kind == Kind::Member)
        {
            return typeByMember(node->function, scope, node->items, regionFor, field);
        }
        throw ProgramError{"не тип"};
    case Kind::Reference:
    {
        const Node* operand = node->operand;
        if (operand->kind == Kind::FunctionType)
        {
            const TypePtr function = resolveType(operand, scope, regionFor, field, "внутренний");
            Region* captured = regionFor(role, node->label, siteOf(node));
            return functionType(
                node->mutableAccess ? "изм" : "замыкание", function->items, function->target, {captured});
        }
        if (operand->kind == Kind::Name && operand->name == "Регион")
        {
            return arenaType(regionFor(role, node->label, siteOf(node)));
        }
        if (operand->kind == Kind::DynType)
        {
            return referenceType(node->mutableAccess, regionFor(role, node->label, siteOf(node)), unknownType("дин"));
        }
        Region* region = regionFor(role, node->label, siteOf(node));
        const TypePtr target = resolveType(operand, scope, regionFor, field, "внутренний");
        return referenceType(node->mutableAccess, region, target);
    }
    case Kind::OptionalType:
        return optionalType(resolveType(node->operand, scope, regionFor, field, role));
    case Kind::SliceType:
    case Kind::SentinelSlice:
    {
        Region* region = regionFor(role, std::nullopt, siteOf(node));
        const TypePtr element = resolveType(node->operand, scope, regionFor, field, "внутренний");
        return sliceType(node->mutableAccess, region, element);
    }
    case Kind::ArrayType:
        return arrayType(resolveType(node->operand, scope, regionFor, field, role), node->length);
    case Kind::RawPointer:
    case Kind::SentinelPointer:
        return simpleType("указатель");
    case Kind::DynType:
        return unknownType("дин");
    case Kind::FunctionType:
    {
        std::vector<TypePtr> parameters;
        for (const Node* parameter : node->items)
        {
            if (parameter->type != nullptr)
            {
                parameters.push_back(resolveType(parameter->type, scope, regionFor, field, "внутренний"));
            }
        }
        const TypePtr result =
            node->result != nullptr ? resolveType(node->result, scope, regionFor, field, "внутренний") : voidType();
        return functionType("указатель", std::move(parameters), result, {});
    }
    case Kind::Tuple:
    {
        std::vector<TypePtr> items;
        for (const Node* item : node->items)
        {
            items.push_back(resolveType(item, scope, regionFor, field, role));
        }
        return tupleType(std::move(items));
    }
    case Kind::Literal:
        return simpleType("число");
    default:
        throw ProgramError{"не тип (" + kindText(node->kind) + ")"};
    }
}

TypePtr Program::typeByNameNode(const Node* node, const TypeScope& scope, const std::vector<const Node*>& arguments,
    const RegionFor& regionFor, bool field)
{
    const std::string& name = *node->name;
    const std::string key = nameKey(name);
    if (const auto found = scope.parameters.find(key); found != scope.parameters.end())
    {
        return found->second;
    }
    if (name == "Сам" && scope.self)
    {
        return scope.self;
    }
    if (name == "стр")
    {
        return stringType(regionFor("внешний", std::nullopt, siteOf(node)));
    }
    if (isSimpleName(name))
    {
        return simpleType(name);
    }
    if (name == "Вектор")
    {
        std::string element = "в32";
        if (!arguments.empty() && arguments.front()->kind == Kind::Name)
        {
            element = *arguments.front()->name;
        }
        return simpleType("вектор/" + element);
    }
    TypeDecl** decl = scope.unit->types.find(key);
    if (decl == nullptr && prelude != nullptr)
    {
        decl = prelude->types.find(key);
    }
    if (decl != nullptr)
    {
        return instance(*decl, arguments, scope, regionFor, field);
    }
    if (Constant** constant = scope.unit->constants.find(key))
    {
        if (const TypePtr alias = constantAsType(**constant))
        {
            return freshenAlias(alias, regionFor, siteOf(node));
        }
    }
    if (scope.unit->imports.contains(key))
    {
        throw ProgramError{"модуль вместо типа"};
    }
    throw ProgramError{"неизвестный тип " + name};
}

TypePtr Program::freshenAlias(const TypePtr& type, const RegionFor& regionFor, Site site)
{
    RegionMap replacements;
    for (Region* region : regionsOf(type))
    {
        if (!replacements.contains(region))
        {
            replacements[region] = regionFor("внутренний", std::nullopt, site);
        }
    }
    return substitute(type, replacements);
}

TypePtr Program::typeByMember(const Node* node, const TypeScope& scope, const std::vector<const Node*>& arguments,
    const RegionFor& regionFor, bool field)
{
    if (node->object->kind == Kind::Name)
    {
        if (Unit** target = scope.unit->imports.find(nameKey(*node->object->name)))
        {
            const std::string key = nameKey(*node->name);
            if (TypeDecl** decl = (*target)->types.find(key))
            {
                const TypeScope targetScope{*target, {}, nullptr};
                return instance(*decl, arguments, targetScope, regionFor, field, &scope);
            }
            if (Constant** constant = (*target)->constants.find(key))
            {
                if (const TypePtr alias = constantAsType(**constant))
                {
                    return freshenAlias(alias, regionFor, siteOf(node));
                }
            }
        }
    }
    throw ProgramError{"неизвестный тип"};
}

TypePtr Program::instance(const TypeDecl* decl, const std::vector<const Node*>& arguments, const TypeScope& scope,
    const RegionFor& regionFor, bool field, const TypeScope* argumentScope)
{
    const TypeScope& argumentsIn = argumentScope != nullptr ? *argumentScope : scope;
    if (decl->builtin && decl->name == "Рег")
    {
        return regValueType(regionFor("внутренний", std::nullopt, siteOf(decl->node)));
    }
    std::vector<TypePtr> types;
    for (const Node* argument : arguments)
    {
        if (argument->kind == Kind::Literal)
        {
            types.push_back(simpleType("число"));
        }
        else
        {
            types.push_back(resolveType(argument, argumentsIn, regionFor, field, "внутренний"));
        }
    }
    while (types.size() < decl->typeParameters.size())
    {
        types.push_back(unknownType("тип"));
    }
    std::vector<Region*> objectRegions;
    for (size_t index = 0; index < decl->regionParameters.size(); ++index)
    {
        objectRegions.push_back(regionFor("внутренний", std::nullopt, siteOf(decl->node)));
    }
    if (decl->capsule && !objectRegions.empty())
    {
        const Region* base = objectRegions.front();
        objectRegions.front() =
            regions.make(RegionKind::Capsule, base->parameter.value_or(decl->name), siteOf(decl->node));
    }
    if (decl->name == "Рег" && decl->unit->name == MEMORY)
    {
        return regValueType(
            !objectRegions.empty() ? objectRegions.front() : regionFor("внутренний", std::nullopt, siteOf(decl->node)));
    }
    return compositeType(decl, std::move(types), std::move(objectRegions));
}

void Program::header(FunctionDecl& function)
{
    if (function.headerReady)
    {
        return;
    }
    function.headerReady = true;
    Unit* unit = function.unit;
    const Node* signature = function.signature;
    TypeMap parameters;
    if (signature->owner)
    {
        const std::string key = nameKey(*signature->owner);
        TypeDecl** owner = unit->types.find(key);
        if (owner == nullptr)
        {
            owner = prelude->types.find(key);
        }
        if (owner != nullptr)
        {
            function.owner = *owner;
        }
        else if (isSimpleName(*signature->owner) || *signature->owner == "стр")
        {
            function.builtinOwner = *signature->owner;
        }
        else
        {
            throw ProgramError{"неизвестный владелец " + *signature->owner};
        }
        for (const Node* parameter : signature->ownerParameters)
        {
            parameters[nameKey(*parameter->name)] = typeParameter(*parameter->name);
            function.ownerParameters.push_back(*parameter->name);
        }
    }
    for (const Node* parameter : signature->items)
    {
        if (parameter->comptime)
        {
            parameters[nameKey(*parameter->name)] = typeParameter(*parameter->name);
            function.comptime.push_back(*parameter->name);
        }
    }
    function.requiresRegion = signature->requirement.has_value();
    if (function.requiresRegion)
    {
        function.context = regions.make(RegionKind::Signature, "контекст", siteOf(signature));
        function.context->role = "контекст";
    }
    TypePtr selfType;
    if (function.owner != nullptr)
    {
        std::vector<TypePtr> items;
        const std::vector<std::string>& names =
            function.ownerParameters.empty() ? function.owner->typeParameters : function.ownerParameters;
        for (const std::string& name : names)
        {
            const auto found = parameters.find(nameKey(name));
            items.push_back(found != parameters.end() ? found->second : typeParameter(name));
        }
        selfType = compositeType(function.owner, std::move(items), {});
    }
    const TypeScope scope{unit, parameters, selfType};
    std::vector<Region*>& signatureRegions = function.signatureRegions;
    const auto make = [this, &signatureRegions](const std::string& role, const std::optional<std::string>& label,
                          Site site, const std::optional<std::string>& parameter)
    {
        Region* region = regions.make(RegionKind::Signature, label.value_or(role), std::move(site));
        region->role = role;
        region->parameter = parameter;
        region->label = label;
        signatureRegions.push_back(region);
        return region;
    };
    auto labels = std::make_shared<Ordered<Region*>>();
    const auto factory = [&make, labels](const std::optional<std::string>& parameter) -> RegionFor
    {
        return [&make, labels, parameter](
                   const std::string& role, const std::optional<std::string>& label, Site site) -> Region*
        {
            if (label)
            {
                const std::string key = nameKey(*label);
                if (!labels->contains(key))
                {
                    labels->set(key, make("метка", label, site, parameter));
                }
                return *labels->find(key);
            }
            return make(role, std::nullopt, site, parameter);
        };
    };
    for (const Node* parameter : signature->items)
    {
        const std::string name = parameter->name.value_or("");
        if (parameter->comptime)
        {
            function.parameters.push_back(Parameter{name, "компил", metaType(), true, false, parameter});
            continue;
        }
        const std::string& form = parameter->op;
        if (form == "сам" || form == "&сам" || form == "&изм сам")
        {
            if (!selfType)
            {
                if (function.builtinOwner)
                {
                    const TypePtr base = *function.builtinOwner == "стр"
                        ? stringType(make("внешний", std::nullopt, siteOf(parameter), std::string("сам")))
                        : simpleType(*function.builtinOwner);
                    function.parameters.push_back(Parameter{"сам", form, base, false, false, parameter});
                    continue;
                }
                throw ProgramError{"сам вне метода"};
            }
            const RegionFor selfRegion = factory(std::string("сам"));
            if (function.owner->name == "Рег" && function.owner->unit->name == MEMORY)
            {
                function.parameters.push_back(Parameter{"сам", form,
                    regValueType(selfRegion("внутренний", std::nullopt, siteOf(parameter))), false, false, parameter});
                continue;
            }
            std::vector<Region*> innerRegions;
            for (size_t index = 0; index < function.owner->regionParameters.size(); ++index)
            {
                innerRegions.push_back(selfRegion("внутренний", std::nullopt, siteOf(parameter)));
            }
            const TypePtr innerSelf = compositeType(function.owner, selfType->items, std::move(innerRegions));
            TypePtr type = innerSelf;
            if (form != "сам")
            {
                type = referenceType(
                    form == "&изм сам", selfRegion("внешний", std::nullopt, siteOf(parameter)), innerSelf);
            }
            function.parameters.push_back(Parameter{"сам", form, type, false, false, parameter});
            continue;
        }
        if (form == "пакет")
        {
            function.parameters.push_back(Parameter{name, "пакет", unknownType("пакет"), false, false, parameter});
            continue;
        }
        const TypePtr type = resolveType(parameter->type, scope, factory(name));
        function.parameters.push_back(Parameter{name, form, type, false, parameter->mutableAccess, parameter});
    }
    if (signature->result != nullptr)
    {
        function.result = resolveType(signature->result, scope, factory(std::nullopt), false, "результат");
        for (Region* region : signatureRegions)
        {
            if (!region->parameter && (region->role == "внешний" || region->role == "внутренний"))
            {
                region->role = "результат";
            }
        }
    }
    if (function.builtin)
    {
        function.contract = defaultContract(function);
    }
}

std::vector<Contract> Program::defaultContract(const FunctionDecl& function)
{
    std::vector<Region*> outer;
    std::vector<Region*> inner;
    std::vector<Region*> result;
    for (Region* region : function.signatureRegions)
    {
        if (region->role == "внешний")
        {
            outer.push_back(region);
        }
        else if (region->role == "внутренний")
        {
            inner.push_back(region);
        }
        else if (region->role == "результат")
        {
            result.push_back(region);
        }
    }
    std::vector<Contract> contract;
    const auto both = [&contract](Region* first, Region* second)
    {
        contract.push_back(Contract{first, second, {}, nullptr});
        contract.push_back(Contract{second, first, {}, nullptr});
    };
    if (function.context != nullptr)
    {
        for (Region* region : inner)
        {
            both(function.context, region);
        }
        for (Region* region : result)
        {
            both(function.context, region);
        }
        return contract;
    }
    if (!inner.empty())
    {
        Region* main = inner.front();
        for (size_t index = 1; index < inner.size(); ++index)
        {
            both(main, inner[index]);
        }
        for (Region* region : result)
        {
            both(main, region);
        }
        return contract;
    }
    for (Region* region : result)
    {
        for (Region* external : outer)
        {
            contract.push_back(Contract{external, region, {}, nullptr});
        }
        if (outer.empty())
        {
            both(regions.staticRegion(), region);
        }
    }
    return contract;
}

Ordered<FunctionDecl*>* Program::methodsOf(const TypePtr& type)
{
    if (!type)
    {
        return nullptr;
    }
    if (type->kind == TypeKind::Composite)
    {
        return &const_cast<TypeDecl*>(type->decl)->methods;
    }
    if (type->kind == TypeKind::Slice && type->string)
    {
        return prelude->methods.find(nameKey("стр"));
    }
    if (type->kind == TypeKind::Simple)
    {
        return prelude->methods.find(nameKey(type->name));
    }
    if (type->kind == TypeKind::RegValue)
    {
        Unit* memory = unitNamed(std::string(MEMORY));
        return memory != nullptr ? memory->methods.find(nameKey("Рег")) : nullptr;
    }
    return nullptr;
}

}
