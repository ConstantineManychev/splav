#include "sema/memory/body.hpp"

#include "sema/naming.hpp"

#include <algorithm>

namespace splav::memory
{

namespace
{

uint64_t nextBindingNumber = 1;

bool hasStep(const Place& place, Step::Kind kind)
{
    return std::any_of(place.path.begin(), place.path.end(), [kind](const Step& step) { return step.kind == kind; });
}

std::vector<Step> extended(const std::vector<Step>& path, std::initializer_list<Step> more)
{
    std::vector<Step> result = path;
    result.insert(result.end(), more);
    return result;
}

PlacePtr makePlace(Binding* root, std::vector<Step> path, TypePtr type, bool tracked, Region* region, bool writable,
    const Node* node, std::vector<Region*> pathRegions = {}, bool readOnly = false, bool viaShared = false)
{
    auto place = std::make_shared<Place>();
    place->root = root;
    place->path = std::move(path);
    place->type = std::move(type);
    place->tracked = tracked;
    place->region = region;
    place->writable = writable;
    place->node = node;
    place->pathRegions = std::move(pathRegions);
    place->readOnly = readOnly;
    place->viaShared = viaShared;
    return place;
}

bool leadingLowercase(const std::string& name)
{
    return name.starts_with("_") || !startsUppercase(name);
}

}

bool isAccess(PointKind kind)
{
    switch (kind)
    {
    case PointKind::Read:
    case PointKind::Move:
    case PointKind::Borrow:
    case PointKind::Write:
    case PointKind::Overwrite:
    case PointKind::BorrowRegion:
        return true;
    default:
        return false;
    }
}

bool Step::operator==(const Step& other) const
{
    return kind == other.kind && name == other.name;
}

bool Step::operator<(const Step& other) const
{
    return std::tie(kind, name) < std::tie(other.kind, other.name);
}

std::string Place::description(bool english) const
{
    if (root == nullptr)
    {
        return english ? "a temporary value" : "временное значение";
    }
    std::string result = root->name;
    for (const Step& step : path)
    {
        if (step.kind == Step::Kind::Field)
        {
            result += "." + step.name;
        }
        else if (step.kind == Step::Kind::Index)
        {
            result += "[…]";
        }
    }
    return result;
}

Analysis::Analysis(Program& owner, FunctionDecl& analysed, Findings& reports, Analysis* outer, const TypeMap* instance)
    : program(owner), function(analysed), unit(analysed.unit), source(analysed.unit->source), findings(reports),
      parent(outer), instanceTypes(instance != nullptr ? *instance : TypeMap{})
{
}

std::string Analysis::say(std::string_view russian, std::string_view english) const
{
    return program.say(russian, english);
}

std::string Analysis::text(const Node* node) const
{
    return std::string(source.substr(node->first, node->last - node->first));
}

Value Analysis::make(TypePtr type, const Node* node, size_t start) const
{
    Value value;
    value.type = std::move(type);
    value.node = node;
    value.start = start;
    return value;
}

void Analysis::error(Site site, uint16_t code, std::string message, std::vector<Note> notes, std::string anchor)
{
    findings.items.push_back(
        Finding{unit, std::move(site), code, std::move(message), std::move(notes), std::move(anchor)});
}

void Analysis::note(const Node* node, const std::string& what)
{
    unsupported.emplace_back(node != nullptr ? node->line : 0, what);
}

Point* Analysis::point(PointKind kind, Site site, PointData data)
{
    if (inDeferred)
    {
        data.fromDeferred = true;
    }
    Point& created = pointStore.emplace_back();
    created.number = points.size();
    created.kind = kind;
    created.site = std::move(site);
    created.data = std::move(data);
    points.push_back(&created);
    if (current != nullptr)
    {
        link(current, &created);
    }
    current = &created;
    return &created;
}

void Analysis::link(Point* from, Point* to)
{
    from->next.push_back(to);
    to->previous.push_back(from);
}

void Analysis::constrain(Region* large, Region* small, Site site, const std::string& kind, const ConstraintData& data)
{
    if (large == small || large == nullptr || small == nullptr)
    {
        return;
    }
    constraints.push_back(Constraint{large, small, site, kind, data, constraints.size()});
    Region* support = large->support;
    if (large->kind == RegionKind::Capsule && support != nullptr && small->kind != RegionKind::Capsule
        && support != small)
    {
        constraints.push_back(Constraint{support, small, site, "опора", data, constraints.size()});
    }
}

Region* Analysis::newCapsule(const std::string& name, Site site, Region* origin, Region* support)
{
    Region* region = program.regions.make(RegionKind::Capsule, name, std::move(site));
    region->hasEnds = true;
    region->source = origin;
    region->support = support;
    capsules.push_back(region);
    return region;
}

TypePtr Analysis::freshCapsules(const TypePtr& type, Site site, const std::string& name, Region* support)
{
    return replaceCapsules(type, [&](const TypePtr&) { return newCapsule(name, site, nullptr, support); });
}

TypePtr Analysis::placeCapsules(
    const Place& base, const std::vector<Step>& path, const TypePtr& type, Site site, Region* support)
{
    if (base.root == nullptr)
    {
        return freshCapsules(type, site, show(type), support);
    }
    for (const auto& [key, cached] : placeCapsuleCache)
    {
        if (key.first == base.root && key.second == path)
        {
            return cached;
        }
    }
    Place named;
    named.root = base.root;
    named.path = path;
    const TypePtr fresh = freshCapsules(type, site, named.description(), support);
    placeCapsuleCache.emplace_back(std::make_pair(base.root, path), fresh);
    return fresh;
}

void Analysis::endCapsules(const Place& place, Point* at, bool resetCache)
{
    if (place.root == nullptr || hasStep(place, Step::Kind::Deref) || hasStep(place, Step::Kind::Slice))
    {
        return;
    }
    std::vector<Region*> regions = capsuleRegions(place.type);
    for (auto entry = placeCapsuleCache.begin(); entry != placeCapsuleCache.end();)
    {
        const auto& [root, path] = entry->first;
        const bool prefix = root == place.root && path.size() >= place.path.size()
            && std::equal(place.path.begin(), place.path.end(), path.begin());
        if (prefix)
        {
            const std::vector<Region*> more = capsuleRegions(entry->second);
            regions.insert(regions.end(), more.begin(), more.end());
            if (resetCache)
            {
                entry = placeCapsuleCache.erase(entry);
                continue;
            }
        }
        ++entry;
    }
    for (Region* region : regions)
    {
        if (region->kind == RegionKind::Capsule && region->hasEnds && region->support == nullptr)
        {
            region->ends.push_back(at->number);
        }
    }
}

void Analysis::subtype(
    const TypePtr& sub, const TypePtr& super, Site site, const std::string& kind, const ConstraintData& data)
{
    if (sub == super || !sub || !super)
    {
        return;
    }
    if (sub->simple("никогда"))
    {
        return;
    }
    if (super->kind == TypeKind::Optional && sub->kind != TypeKind::Optional)
    {
        subtype(sub, super->target, site, kind, data);
        return;
    }
    if ((sub->kind == TypeKind::Reference && super->kind == TypeKind::Reference)
        || (sub->kind == TypeKind::Slice && super->kind == TypeKind::Slice))
    {
        constrain(sub->region, super->region, site, kind, data);
        if (super->mutableAccess)
        {
            equal(sub->target, super->target, site, kind, data);
        }
        else
        {
            subtype(sub->target, super->target, site, kind, data);
        }
    }
    else if ((sub->kind == TypeKind::Optional && super->kind == TypeKind::Optional)
        || (sub->kind == TypeKind::Array && super->kind == TypeKind::Array))
    {
        subtype(sub->target, super->target, site, kind, data);
    }
    else if (sub->kind == TypeKind::Tuple && super->kind == TypeKind::Tuple)
    {
        for (size_t index = 0; index < std::min(sub->items.size(), super->items.size()); ++index)
        {
            subtype(sub->items[index], super->items[index], site, kind, data);
        }
    }
    else if (sub->kind == TypeKind::Composite && super->kind == TypeKind::Composite && sub->decl == super->decl)
    {
        for (size_t index = 0; index < std::min(sub->regions.size(), super->regions.size()); ++index)
        {
            if (index == 0 && capsule(sub->decl))
            {
                continue;
            }
            constrain(sub->regions[index], super->regions[index], site, kind, data);
            if (sub->decl->invariantRegion(index))
            {
                constrain(super->regions[index], sub->regions[index], site, kind, data);
            }
        }
        for (size_t index = 0; index < std::min(sub->items.size(), super->items.size()); ++index)
        {
            if (sub->decl->invariantType(index))
            {
                equal(sub->items[index], super->items[index], site, kind, data);
            }
            else
            {
                subtype(sub->items[index], super->items[index], site, kind, data);
            }
        }
    }
    else if (sub->kind == TypeKind::Arena && super->kind == TypeKind::Arena)
    {
        constrain(sub->region, super->region, site, kind, data);
        constrain(super->region, sub->region, site, kind, data);
    }
    else if (sub->kind == TypeKind::Function && super->kind == TypeKind::Function)
    {
        for (Region* first : sub->regions)
        {
            for (Region* second : super->regions)
            {
                constrain(first, second, site, kind, data);
            }
        }
        if (sub->target && super->target)
        {
            subtype(sub->target, super->target, site, kind, data);
        }
    }
}

void Analysis::equal(
    const TypePtr& first, const TypePtr& second, Site site, const std::string& kind, const ConstraintData& data)
{
    subtype(first, second, site, kind, data);
    subtype(second, first, site, kind, data);
}

TypePtr Analysis::fresh(const TypePtr& type, Site site, const std::string& name)
{
    if (!type || type->kind == TypeKind::RegValue)
    {
        return type;
    }
    RegionMap replacements;
    for (Region* region : regionsOf(type))
    {
        if (!replacements.contains(region))
        {
            replacements[region] = program.regions.variable(name, site);
        }
    }
    return substitute(type, replacements);
}

void Analysis::hold(const std::optional<Value>& value, size_t at, const Node*)
{
    if (!value)
    {
        return;
    }
    for (Region* region : regionsOf(value->type))
    {
        if (region->kind == RegionKind::Variable || region->kind == RegionKind::Borrow
            || region->kind == RegionKind::Block || region->kind == RegionKind::Value)
        {
            ranges.push_back(Range{region, value->start, at});
        }
    }
}

size_t Analysis::currentNumber() const
{
    return current != nullptr ? current->number : points.size();
}

Scope* Analysis::enter(const std::string& kind, const Node* node, Region* region, LoopInfo* loop)
{
    Scope& scope = scopeStore.emplace_back();
    scope.kind = kind;
    scope.node = node;
    scope.region = region;
    scope.loop = loop;
    scopes.push_back(&scope);
    return &scope;
}

Binding* Analysis::newBinding(const std::string& name, TypePtr type, bool mutableAccess, const Node* node, Scope* scope,
    bool temporary, bool parameter)
{
    Binding& binding = bindingStore.emplace_back();
    binding.number = nextBindingNumber++;
    binding.name = name;
    binding.mutableAccess = mutableAccess;
    binding.node = node;
    binding.scope = scope;
    binding.temporary = temporary;
    binding.parameter = parameter;
    binding.linear = linear(type);
    binding.reg = type && type->kind == TypeKind::RegValue ? type->region : nullptr;
    binding.type = std::move(type);
    return &binding;
}

void Analysis::account(Binding* binding)
{
    scopes.back()->bindings.push_back(binding);
    binding->scope = scopes.back();
    binding->blocks.clear();
    for (Scope* scope : scopes)
    {
        if (scope->region != nullptr)
        {
            binding->blocks.push_back(scope->region);
        }
    }
    bindings.push_back(binding);
}

void Analysis::declare(Binding* binding, const Node* node, PointKind kind)
{
    account(binding);
    PointData data;
    data.binding = binding;
    point(kind, siteOf(node), data);
}

Binding* Analysis::findBinding(const std::string& name)
{
    const std::string key = nameKey(name);
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
    {
        for (auto binding = (*scope)->bindings.rbegin(); binding != (*scope)->bindings.rend(); ++binding)
        {
            if (nameKey((*binding)->name) == key)
            {
                return *binding;
            }
        }
    }
    if (parent != nullptr)
    {
        if (Binding* outer = parent->findBinding(name))
        {
            return capture(outer);
        }
    }
    return nullptr;
}

Binding* Analysis::capture(Binding* outer)
{
    for (const Capture& existing : captures)
    {
        if (existing.outer == outer)
        {
            return existing.proxy;
        }
    }
    Region* region = program.regions.make(RegionKind::Signature, "захват " + outer->name, siteOf(outer->node));
    region->role = "захват";
    region->parameter = outer->name;
    Binding* proxy = nullptr;
    if (copyCapture)
    {
        proxy = newBinding(outer->name, outer->type, false, outer->node, scopes.front(), false, true);
    }
    else
    {
        proxy = newBinding(
            outer->name, referenceType(false, region, outer->type), false, outer->node, scopes.front(), false, true);
        proxy->capture = region;
        proxy->mutableOutside = outer->mutableAccess;
    }
    proxy->reg = outer->reg;
    proxy->blocks.clear();
    scopes.front()->bindings.push_back(proxy);
    bindings.push_back(proxy);
    captures.push_back(Capture{outer, proxy, {}, region});
    return proxy;
}

void Analysis::markCapture(Binding* binding, const std::string& kind)
{
    for (Capture& entry : captures)
    {
        if (entry.proxy == binding)
        {
            entry.kinds.insert(kind);
        }
    }
}

void Analysis::exitTo(Scope* target, Site site, const std::string& kind)
{
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
    {
        closeScope(*scope, site, kind);
        if (*scope == target)
        {
            break;
        }
    }
}

void Analysis::closeScope(Scope* scope, Site site, const std::string& kind)
{
    const std::vector<const Node*> deferred = scope->deferred;
    for (auto expression = deferred.rbegin(); expression != deferred.rend(); ++expression)
    {
        point(PointKind::Deferred, siteOf(*expression));
        const bool previous = inDeferred;
        inDeferred = true;
        evaluate(*expression, nullptr, "инструкция");
        inDeferred = previous;
    }
    if (!scope->bindings.empty())
    {
        PointData data;
        data.bindings = scope->bindings;
        data.scope = scope;
        data.exit = kind;
        point(PointKind::ScopeEnd, site, data);
    }
    if (scope->region != nullptr)
    {
        PointData data;
        data.region = scope->region;
        Point* ending = point(PointKind::RegionEnd, site, data);
        scope->region->ends.push_back(ending->number);
    }
}

void Analysis::leaveScope(Site site)
{
    Scope* scope = scopes.back();
    if (current != nullptr)
    {
        closeScope(scope, site, "блок");
    }
    scopes.pop_back();
}

void Analysis::run()
{
    copyCapture = false;
    const Node* item = function.node;
    point(PointKind::Start, siteOf(item));
    Scope* scope = enter("функция", item);
    if (function.context != nullptr)
    {
        contexts.push_back(function.context);
    }
    const auto boundType = [&](const std::string& name)
    {
        const auto found = instanceTypes.find(nameKey(name));
        return found != instanceTypes.end() ? found->second : typeParameter(name);
    };
    for (const Parameter& parameter : function.parameters)
    {
        if (parameter.comptime)
        {
            typeArguments[nameKey(parameter.name)] = boundType(parameter.name);
            continue;
        }
        const TypePtr original =
            instanceTypes.empty() ? parameter.type : substitute(parameter.type, RegionMap{}, &instanceTypes);
        const TypePtr type = freshCapsules(original, siteOf(parameter.node), parameter.name);
        Binding* binding =
            newBinding(parameter.name, type, parameter.mutableAccess, parameter.node, scope, false, true);
        declare(binding, parameter.node);
        addKnown(original);
    }
    for (const std::string& name : function.ownerParameters)
    {
        typeArguments[nameKey(name)] = boundType(name);
    }
    declaredResult = function.result;
    if (!instanceTypes.empty() && declaredResult)
    {
        declaredResult = substitute(declaredResult, RegionMap{}, &instanceTypes);
    }
    for (const Node* statement : function.body->items)
    {
        this->statement(statement);
    }
    if (current != nullptr)
    {
        const Site closing = siteOf(function.body->lastToken(source));
        if (declaredResult && !emptyResult(declaredResult))
        {
            note(function.body, "функция без возврата значения");
        }
        PointData data;
        data.form = "конец";
        data.anchor = "}";
        point(PointKind::Exit, closing, data);
        exitTo(scope, closing, "конец");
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

bool Analysis::emptyResult(const TypePtr& type) const
{
    return type->simple("пусто") || type->simple("никогда");
}

void Analysis::addKnown(const TypePtr& type)
{
    for (const auto& fact : soundnessFacts(type))
    {
        known.insert(fact);
    }
}

std::vector<std::pair<Region*, Region*>> Analysis::soundnessFacts(const TypePtr& type)
{
    std::vector<std::pair<Region*, Region*>> result;
    if (!type)
    {
        return result;
    }
    const auto append = [&result](const std::vector<std::pair<Region*, Region*>>& more)
    { result.insert(result.end(), more.begin(), more.end()); };
    if (type->kind == TypeKind::Reference)
    {
        std::vector<Region*> regions = regionsOf(type->target);
        const std::vector<Region*> capsuled = capsuleRegions(type->target);
        regions.insert(regions.end(), capsuled.begin(), capsuled.end());
        for (Region* region : regions)
        {
            result.emplace_back(region, type->region);
        }
        append(soundnessFacts(type->target));
    }
    else if (type->kind == TypeKind::Slice)
    {
        for (Region* region : regionsOf(type->target))
        {
            result.emplace_back(region, type->region);
        }
        append(soundnessFacts(type->target));
    }
    else if (type->kind == TypeKind::Composite)
    {
        if (!type->regions.empty())
        {
            Region* object = type->regions.front();
            for (size_t index = 1; index < type->regions.size(); ++index)
            {
                result.emplace_back(type->regions[index], object);
            }
            for (const TypePtr& argument : type->items)
            {
                for (Region* region : regionsOf(argument))
                {
                    result.emplace_back(region, object);
                }
            }
        }
        for (const TypePtr& argument : type->items)
        {
            append(soundnessFacts(argument));
        }
    }
    else if (type->kind == TypeKind::Optional)
    {
        append(soundnessFacts(type->target));
    }
    else if (type->kind == TypeKind::Tuple)
    {
        for (const TypePtr& item : type->items)
        {
            append(soundnessFacts(item));
        }
    }
    return result;
}

void Analysis::block(const Node* node, const std::string& kind, Region* region)
{
    enter(kind, node, region);
    for (const Node* statement : node->items)
    {
        this->statement(statement);
    }
    leaveScope(siteOf(node->lastToken(source)));
}

void Analysis::statement(const Node* node)
{
    switch (node->kind)
    {
    case Kind::Binding:
        bindingStatement(node);
        break;
    case Kind::Assign:
        assignment(node);
        break;
    case Kind::Expression:
    {
        const Value value = evaluate(node->value, nullptr, "инструкция");
        if (linear(value.type) && !value.place)
        {
            error(siteOf(node), 411,
                say("линейное значение типа `", "linear value of type `") + show(value.type)
                    + say("` не потреблено", "` is not consumed"));
        }
        break;
    }
    case Kind::Discard:
    {
        const Value value = evaluate(node->value);
        if (linear(value.type))
        {
            error(siteOf(node->value), 414,
                say("линейное значение типа `", "linear value of type `") + show(value.type)
                    + say("` нельзя отбросить: его потребляют", "` cannot be discarded: it must be consumed"));
        }
        hold(value, point(PointKind::Use, siteOf(node))->number);
        break;
    }
    case Kind::Return:
        returnStatement(node);
        break;
    case Kind::Break:
    case Kind::Continue:
        jump(node);
        break;
    case Kind::If:
        ifStatement(node);
        break;
    case Kind::Loop:
        loop(node);
        break;
    case Kind::Region:
        region(node);
        break;
    case Kind::Through:
        through(node);
        break;
    case Kind::TogetherBlock:
        recordSuspension(SuspensionEntry{SuspensionEntry::Kind::Source, nullptr, node,
            say("`вместе` ждёт свои ветви", "`вместе` waits for its branches"), std::nullopt, {}});
        block(node->body, "вместе");
        break;
    case Kind::UnsafeBlock:
        block(node->body, "опасно");
        break;
    case Kind::Defer:
        defer(node);
        break;
    case Kind::Spawn:
        spawn(node);
        break;
    default:
        note(node, "инструкция " + kindText(node->kind));
        break;
    }
}

void Analysis::bindingStatement(const Node* node)
{
    TypePtr type;
    if (node->type != nullptr)
    {
        type = resolveType(node->type, "привязка");
    }
    if (node->value == nullptr)
    {
        if (!type)
        {
            type = unknownType("без значения");
        }
        Binding* binding = newBinding(*node->name, type, node->mutableAccess, node, scopes.back());
        declare(binding, node, PointKind::Declare);
        return;
    }
    const Value value = evaluate(node->value, type);
    bindValue(*node->name, node->mutableAccess, value, node, type);
}

Binding* Analysis::bindValue(
    const std::string& name, bool mutableAccess, std::optional<Value> value, const Node* node, TypePtr type)
{
    if (!value)
    {
        value = make(unknownType("нет значения"), node, currentNumber());
    }
    if (!type)
    {
        type = fresh(value->type, siteOf(node), name);
    }
    type = freshCapsules(type, siteOf(node), name);
    Binding* binding = newBinding(name, type, mutableAccess, node, scopes.back());
    binding->tracks = value->tracked;
    binding->readOnly = value->readOnly;
    binding->fromCopy = value->fromCopy;
    if (value->type->kind == TypeKind::RegValue)
    {
        binding->type = value->type;
        binding->reg = value->type->region;
    }
    ConstraintData data;
    data.present = true;
    data.binding = binding;
    subtype(value->type, binding->type, siteOf(node), "привязка", data);
    account(binding);
    PointData pointData;
    pointData.binding = binding;
    Point* defined = point(PointKind::Define, siteOf(node), pointData);
    hold(value, defined->number);
    return binding;
}

void Analysis::assignment(const Node* node)
{
    const Node* target = node->left;
    const bool plain = node->op == "=";
    if (plain && target->kind == Kind::Name && findBinding(*target->name) == nullptr && !global(*target->name))
    {
        const Value value = evaluate(node->value);
        bindValue(*target->name, false, value, target);
        return;
    }
    if (plain && (target->kind == Kind::Tuple || target->kind == Kind::CompoundLiteral))
    {
        const Value value = evaluate(node->value);
        destructure(target, value, node);
        return;
    }
    if (plain && target->kind == Kind::Placeholder)
    {
        const Value value = evaluate(node->value);
        hold(value, point(PointKind::Use, siteOf(node))->number);
        return;
    }
    PlacePtr target_place = place(target);
    const TypePtr expected = target_place ? target_place->type : nullptr;
    const Value value = evaluate(node->value, expected);
    if (!target_place)
    {
        return;
    }
    if (!plain)
    {
        PointData data;
        data.place = target_place;
        point(PointKind::Read, siteOf(target), data);
    }
    checkWrite(*target_place, target);
    breakCapsule(target_place, target, say("перезаписано", "is overwritten"));
    if (plain && hasStep(*target_place, Step::Kind::Deref) && containsCapsule(target_place->type))
    {
        overwriteCapsuleByReference(*target_place, target);
    }
    Binding* root = target_place->root;
    if (root != nullptr && target_place->path.empty() && root->linear && plain)
    {
        PointData data;
        data.place = target_place;
        point(PointKind::Overwrite, siteOf(target), data);
    }
    ConstraintData write;
    write.present = true;
    write.place = target_place;
    subtype(value.type, target_place->type, siteOf(node->value), "запись", write);
    bool cached = false;
    for (const auto& [key, type] : placeCapsuleCache)
    {
        cached = cached || (key.first == root && root != nullptr);
    }
    if (plain && (!capsuleRegions(target_place->type).empty() || cached))
    {
        PointData data;
        data.place = target_place;
        endCapsules(*target_place, point(PointKind::CapsuleOverwrite, siteOf(target), data), true);
        if (root != nullptr && target_place->path.empty())
        {
            root->type = freshCapsules(root->type, siteOf(target), root->name);
        }
    }
    Point* at = nullptr;
    if (root != nullptr && target_place->path.empty() && plain)
    {
        if (value.type->kind == TypeKind::RegValue)
        {
            root->reg = value.type->region;
        }
        if (root->type->kind == TypeKind::Reference)
        {
            root->tracks = root->tracks || value.tracked;
        }
        PointData data;
        data.binding = root;
        data.assignment = true;
        at = point(PointKind::Define, siteOf(target), data);
    }
    else
    {
        PointData data;
        data.place = target_place;
        at = point(PointKind::Write, siteOf(target), data);
    }
    hold(value, at->number);
}

bool Analysis::global(const std::string& name) const
{
    const std::string key = nameKey(name);
    return unit->constants.contains(key) || unit->functions.contains(key);
}

void Analysis::checkWrite(const Place& target, const Node* node, const std::string& action)
{
    if (target.readOnly)
    {
        error(siteOf(node), 406,
            "`" + target.description(program.english())
                + say("` доступно только для чтения: оно получено через `&` или копией",
                    "` is read-only: it was obtained through `&` or by copy"));
        return;
    }
    if (!target.writable)
    {
        if (target.root != nullptr && target.path.empty() && !target.root->mutableAccess)
        {
            return;
        }
        if (!action.empty())
        {
            error(siteOf(node), 406,
                action + " `" + target.description(program.english())
                    + say("`, а оно доступно через ссылку для чтения",
                        "`, but it is reachable only through a read-only reference"));
            return;
        }
        error(siteOf(node), 406,
            say("запись в `", "write to `") + target.description(program.english())
                + say("` через ссылку для чтения", "` through a read-only reference"));
        return;
    }
    if (target.viaShared && hasStep(target, Step::Kind::Deref))
    {
        error(siteOf(node), 406,
            say("запись в `", "write to `") + target.description(program.english())
                + say("` через `&изм`, прочитанную через `&`: всё, что за `&`, только читается",
                    "` through `&изм` read through `&`: everything behind `&` is read-only"));
    }
}

void Analysis::destructure(const Node* target, const std::optional<Value>& value, const Node* node)
{
    const TypePtr type = value ? value->type : unknownType("");
    if (target->kind == Kind::Tuple)
    {
        std::vector<TypePtr> types;
        if (type->kind == TypeKind::Tuple)
        {
            types = type->items;
        }
        else
        {
            types.assign(target->items.size(), unknownType("кортеж"));
        }
        for (size_t index = 0; index < std::min(target->items.size(), types.size()); ++index)
        {
            const Node* element = target->items[index];
            Value part = make(types[index], element, value ? value->start : currentNumber());
            part.tracked = value ? value->tracked : false;
            if (element->kind == Kind::Name)
            {
                if (Binding* existing = findBinding(*element->name))
                {
                    PlacePtr existing_place = place(element);
                    ConstraintData write;
                    write.present = true;
                    write.place = existing_place;
                    subtype(part.type, existing_place->type, siteOf(element), "запись", write);
                    if (part.type->kind == TypeKind::RegValue)
                    {
                        existing->reg = part.type->region;
                    }
                    PointData data;
                    data.binding = existing;
                    data.assignment = true;
                    hold(part, point(PointKind::Define, siteOf(element), data)->number);
                }
                else
                {
                    bindValue(*element->name, false, part, element);
                }
            }
            else if (element->kind != Kind::Placeholder)
            {
                destructure(element, part, node);
            }
        }
        return;
    }
    if (target->kind != Kind::CompoundLiteral || type->kind != TypeKind::Composite)
    {
        return;
    }
    Region* own = capsuleRegion(type);
    Region* freshRegion = nullptr;
    if (capsule(type->decl))
    {
        freshRegion = program.regions.make(RegionKind::Value, type->decl->regionField.value_or("рег"), siteOf(target));
        freshRegion->hasEnds = true;
        valueRegions.push_back(freshRegion);
    }
    for (const Labeled& element : target->labeled)
    {
        std::optional<std::string> fieldName = element.label;
        if (!fieldName && element.value->kind == Kind::Name)
        {
            fieldName = element.value->name;
        }
        if (!fieldName)
        {
            continue;
        }
        TypePtr fieldType = fieldOf(type, *fieldName);
        if (!fieldType)
        {
            fieldType = unknownType("поле");
        }
        if (freshRegion != nullptr && type->decl->regionField
            && nameKey(*fieldName) == nameKey(*type->decl->regionField))
        {
            fieldType = regValueType(freshRegion);
        }
        else if (freshRegion != nullptr && own != nullptr)
        {
            fieldType = substitute(fieldType, RegionMap{{own, freshRegion}});
        }
        const Value part = make(fieldType, element.value, value->start);
        if (element.value->kind == Kind::Name)
        {
            bindValue(*element.value->name, false, part, element.value);
        }
        else if (element.value->kind == Kind::Placeholder && linear(fieldType))
        {
            error(siteOf(element.value), 411,
                say("поле `", "field `") + *fieldName
                    + say("` линейного типа отброшено при разборе", "` of linear type is discarded by destructuring"));
        }
    }
}

void Analysis::checkFrame(const TypePtr& type, const Node* node, const std::string& where)
{
    for (const TypePtr& composite : compositesIn(type))
    {
        if (composite->decl != nullptr && composite->decl->frame)
        {
            error(siteOf(node), 402,
                say("значение `[Кадровый]`-типа `", "value of `[Кадровый]` type `") + composite->decl->name
                    + say("` живёт только в кадре: его не кладут в ", "` lives only in the frame: it is not put into ")
                    + where);
            return;
        }
    }
}

void Analysis::ordinaryObject(const TypePtr& type, const Node* node)
{
    for (const TypePtr& composite : compositesIn(type))
    {
        if (composite->decl == nullptr || composite->decl->frame)
        {
            continue;
        }
        for (size_t index = 0; index < composite->regions.size(); ++index)
        {
            if (index == 0 && capsule(composite->decl))
            {
                continue;
            }
            ConstraintData data;
            data.present = true;
            data.typeDecl = composite->decl;
            constrain(composite->regions[index], program.regions.objectRegion(), siteOf(node), "объект", data);
        }
    }
}

void Analysis::recordSuspension(SuspensionEntry entry)
{
    if (findings.suspension)
    {
        findings.suspension->record(function, std::move(entry));
    }
}

void Analysis::recordValueCall(const Node* node, const Node* callee)
{
    std::optional<std::string> parameter;
    if (callee->kind == Kind::Name)
    {
        if (const Binding* binding = findBinding(*callee->name); binding != nullptr && binding->parameter)
        {
            parameter = binding->name;
        }
    }
    recordSuspension(SuspensionEntry{SuspensionEntry::Kind::Value, nullptr, node, {}, parameter, {}});
}

void Analysis::hang(const Value& value, const Node* operand, const std::string& consumer)
{
    if (linear(value.type))
    {
        pending.push_back(Pending{operand, consumer, static_cast<std::ptrdiff_t>(scopes.size())});
    }
}

void Analysis::abandonPending(const Node* exit, const std::string& kind, std::ptrdiff_t bound)
{
    const bool loop = kind == "прервать" || kind == "продолжить";
    for (const Pending& entry : pending)
    {
        if (entry.depth <= bound || !abandoned.insert(entry.operand).second)
        {
            continue;
        }
        error(siteOf(exit), 411,
            say("линейное значение `", "linear value `") + text(entry.operand)
                + say("` уже вычислено для ", "` is already evaluated for ") + entry.consumer
                + say(", но не будет потреблено, если `", " but is not consumed if `") + kind
                + (loop ? say("` выйдет из цикла досрочно", "` leaves the loop early")
                        : say("` выйдет из функции досрочно", "` leaves the function early")),
            {Note{siteOf(entry.operand),
                say("вычислено здесь; вынесите выражение с `", "evaluated here; move the expression with `") + kind
                    + say("` в инструкцию перед ним", "` into a statement before it"),
                nullptr}});
    }
}

void Analysis::returnStatement(const Node* node)
{
    abandonPending(node, "возврат");
    if (node->value != nullptr)
    {
        const Value value = evaluate(node->value, declaredResult);
        if (declaredResult)
        {
            ConstraintData data;
            data.present = true;
            data.returnNode = node;
            subtype(value.type, declaredResult, siteOf(node->value), "возврат", data);
            if (function.closure)
            {
                closureResults.push_back(value.type);
            }
        }
        PointData data;
        data.form = "возврат";
        Point* exit = point(PointKind::Exit, siteOf(node), data);
        hold(value, exit->number);
    }
    else
    {
        PointData data;
        data.form = "возврат";
        point(PointKind::Exit, siteOf(node), data);
    }
    exitTo(scopes.front(), siteOf(node), "возврат");
    functionExits.push_back(current);
    current = nullptr;
}

void Analysis::jump(const Node* node)
{
    const std::string kind = node->kind == Kind::Break ? "прервать" : "продолжить";
    Scope* target = nullptr;
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
    {
        if ((*scope)->loop != nullptr && (!node->label || (*scope)->loop->label == node->label))
        {
            target = *scope;
            break;
        }
    }
    if (target == nullptr)
    {
        note(node, "переход вне цикла");
        current = nullptr;
        return;
    }
    abandonPending(node, kind, std::distance(scopes.begin(), std::find(scopes.begin(), scopes.end(), target)));
    PointData data;
    data.form = kind;
    point(PointKind::Exit, siteOf(node), data);
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
    {
        if (*scope == target)
        {
            break;
        }
        closeScope(*scope, siteOf(node), kind);
    }
    if (node->kind == Kind::Break)
    {
        closeScope(target, siteOf(node), "прервать");
        target->loop->exits.push_back(current);
    }
    else
    {
        target->loop->continues.push_back(current);
    }
    current = nullptr;
}

bool Analysis::bound(const std::string& name) const
{
    const std::string key = nameKey(name);
    for (const Scope* scope : scopes)
    {
        for (const Binding* binding : scope->bindings)
        {
            if (nameKey(binding->name) == key)
            {
                return true;
            }
        }
    }
    return parent != nullptr && parent->bound(name);
}

bool Analysis::mentionsBindings(const Node* node) const
{
    if (node == nullptr)
    {
        return false;
    }
    if (node->kind == Kind::Name && node->name && bound(*node->name))
    {
        return true;
    }
    for (const Node* child : {node->value, node->left, node->right, node->object, node->function, node->operand,
             node->index, node->from, node->to})
    {
        if (mentionsBindings(child))
        {
            return true;
        }
    }
    for (const Node* child : node->items)
    {
        if (mentionsBindings(child))
        {
            return true;
        }
    }
    return false;
}

std::optional<bool> Analysis::comptimeDecision(const Node* node) const
{
    if (!node->comptime || !program.decide || !node->syntax || mentionsBindings(node->condition))
    {
        return std::nullopt;
    }
    return program.decide(*unit, node->syntax, instanceTypes);
}

void Analysis::ifStatement(const Node* node)
{
    if (const std::optional<bool> decided = comptimeDecision(node))
    {
        if (*decided)
        {
            block(node->then);
        }
        else if (node->otherwise != nullptr && node->otherwise->kind == Kind::If)
        {
            ifStatement(node->otherwise);
        }
        else if (node->otherwise != nullptr)
        {
            block(node->otherwise);
        }
        return;
    }
    if (node->comptime)
    {
        Point* branching = current;
        std::vector<Point*> ends;
        current = branching;
        block(node->then);
        ends.push_back(current);
        if (node->otherwise != nullptr)
        {
            current = branching;
            if (node->otherwise->kind == Kind::If)
            {
                ifStatement(node->otherwise);
            }
            else
            {
                block(node->otherwise);
            }
            ends.push_back(current);
        }
        else
        {
            ends.push_back(branching);
        }
        merge(ends, node);
        return;
    }
    auto [yes, no, bound] = condition(node->condition);
    current = yes;
    enter("условие", node);
    for (const auto& [name, value, mutableAccess] : bound)
    {
        bindValue(name, mutableAccess, value, value.node);
    }
    block(node->then);
    if (current != nullptr)
    {
        leaveScope(siteOf(node->then->lastToken(source)));
    }
    else
    {
        scopes.pop_back();
    }
    std::vector<Point*> ends{current};
    current = no;
    if (node->otherwise != nullptr)
    {
        if (node->otherwise->kind == Kind::If)
        {
            ifStatement(node->otherwise);
        }
        else
        {
            block(node->otherwise);
        }
    }
    ends.push_back(current);
    merge(ends, node);
}

void Analysis::merge(const std::vector<Point*>& ends, const Node* node)
{
    std::vector<Point*> alive;
    for (Point* end : ends)
    {
        if (end != nullptr)
        {
            alive.push_back(end);
        }
    }
    if (alive.empty())
    {
        current = nullptr;
        return;
    }
    current = nullptr;
    Point* merged = point(PointKind::Merge, siteOf(node));
    for (Point* end : alive)
    {
        link(end, merged);
    }
    current = merged;
}

std::tuple<Point*, Point*, std::vector<std::tuple<std::string, Value, bool>>> Analysis::condition(const Node* node)
{
    using Bound = std::vector<std::tuple<std::string, Value, bool>>;
    if (node->kind == Kind::Paren)
    {
        return condition(node->value);
    }
    if (node->kind == Kind::Logical && node->op == "и")
    {
        auto [yesLeft, noLeft, boundLeft] = condition(node->left);
        current = yesLeft;
        enter("условие", node);
        for (const auto& [name, value, mutableAccess] : boundLeft)
        {
            bindValue(name, mutableAccess, value, value.node);
        }
        auto [yesRight, noRight, boundRight] = condition(node->right);
        scopes.pop_back();
        Point* no = mergePoint({noLeft, noRight}, node);
        Bound bound = boundLeft;
        bound.insert(bound.end(), boundRight.begin(), boundRight.end());
        return {yesRight, no, bound};
    }
    if (node->kind == Kind::Logical && node->op == "или")
    {
        auto [yesLeft, noLeft, boundLeft] = condition(node->left);
        current = noLeft;
        auto [yesRight, noRight, boundRight] = condition(node->right);
        Point* yes = mergePoint({yesLeft, yesRight}, node);
        return {yes, noRight, Bound{}};
    }
    if (node->kind == Kind::Not)
    {
        auto [yes, no, bound] = condition(node->operand);
        return {no, yes, Bound{}};
    }
    if (node->kind == Kind::Is && !node->negated)
    {
        const Value value = evaluateForMatch(node->value);
        Point* branching = point(PointKind::Check, siteOf(node));
        hold(value, branching->number);
        Bound bound = patternBindings(node->pattern, value);
        Point* yes = point(PointKind::Branch, siteOf(node));
        current = branching;
        Point* no = point(PointKind::Branch, siteOf(node));
        return {yes, no, bound};
    }
    const Value value = evaluate(node);
    Point* branching = point(PointKind::Check, siteOf(node));
    hold(value, branching->number);
    Point* yes = point(PointKind::Branch, siteOf(node));
    current = branching;
    Point* no = point(PointKind::Branch, siteOf(node));
    return {yes, no, Bound{}};
}

Point* Analysis::mergePoint(const std::vector<Point*>& ends, const Node* node)
{
    std::vector<Point*> alive;
    for (Point* end : ends)
    {
        if (end != nullptr)
        {
            alive.push_back(end);
        }
    }
    if (alive.empty())
    {
        return nullptr;
    }
    if (alive.size() == 1)
    {
        return alive.front();
    }
    current = nullptr;
    Point* merged = point(PointKind::Merge, siteOf(node));
    for (Point* end : alive)
    {
        link(end, merged);
    }
    return merged;
}

void Analysis::loop(const Node* node)
{
    Binding* iterator = nullptr;
    if (node->source != nullptr)
    {
        const Value origin = evaluate(node->source, nullptr, "перебор", node->mutableAccess);
        iterator = newBinding(
            "итератор", fresh(origin.type, siteOf(node), "итератор"), true, node->source, scopes.back(), true);
        ConstraintData data;
        data.present = true;
        data.binding = iterator;
        subtype(origin.type, iterator->type, siteOf(node->source), "привязка", data);
        iterator->tracks = origin.tracked;
        account(iterator);
        PointData pointData;
        pointData.binding = iterator;
        hold(origin, point(PointKind::Define, siteOf(node->source), pointData)->number);
    }
    LoopInfo& info = loopStore.emplace_back();
    info.label = node->label;
    info.node = node;
    Point* header = point(PointKind::Header, siteOf(node));
    info.header = header;
    Scope* scope = enter("цикл", node, nullptr, &info);
    Point* conditionExit = nullptr;
    if (node->condition != nullptr)
    {
        auto [yes, no, bound] = condition(node->condition);
        conditionExit = no;
        current = yes;
        for (const auto& [name, value, mutableAccess] : bound)
        {
            bindValue(name, mutableAccess, value, value.node);
        }
    }
    else if (iterator != nullptr)
    {
        PointData data;
        data.place = makePlace(iterator, {}, iterator->type, true, nullptr, true, node->source);
        point(PointKind::Read, siteOf(node->source), data);
        const TypePtr element = iterationElement(iterator->type, node);
        Point* branching = current;
        current = branching;
        conditionExit = point(PointKind::Branch, siteOf(node));
        current = branching;
        point(PointKind::Branch, siteOf(node));
        Value value = make(element, node->pattern, currentNumber());
        value.tracked = iterator->tracks;
        bindLoopPattern(node->pattern, value);
    }
    enter("тело", node->body);
    for (const Node* statement : node->body->items)
    {
        this->statement(statement);
    }
    leaveScope(siteOf(node->body->lastToken(source)));
    if (current != nullptr)
    {
        closeScope(scope, siteOf(node->body->lastToken(source)), "продолжить");
        point(PointKind::Back, siteOf(node));
        link(current, header);
    }
    for (Point* resumed : info.continues)
    {
        if (resumed != nullptr)
        {
            link(resumed, header);
        }
    }
    scopes.pop_back();
    current = nullptr;
    std::vector<Point*> ends = info.exits;
    if (conditionExit != nullptr)
    {
        current = conditionExit;
        closeScope(scope, siteOf(node), "условие");
        ends.push_back(current);
    }
    merge(ends, node);
}

TypePtr Analysis::iterationElement(const TypePtr& type, const Node* node)
{
    if (type->kind == TypeKind::Slice)
    {
        return referenceType(node->mutableAccess && type->mutableAccess, type->region, type->target);
    }
    if (type->kind == TypeKind::Composite)
    {
        if (type->decl->name == "Диапазон")
        {
            return !type->items.empty() ? type->items.front() : unknownType("диапазон");
        }
        if (FunctionDecl* const* next = type->decl->methods.find(nameKey("след")))
        {
            const TypePtr result = methodResult(**next, type);
            if (result->kind == TypeKind::Optional)
            {
                return result->target;
            }
            return result;
        }
    }
    if (type->kind == TypeKind::Simple)
    {
        return type;
    }
    note(node, "перебор " + show(type));
    return unknownType("элемент");
}

TypePtr Analysis::methodResult(FunctionDecl& method, const TypePtr& receiver)
{
    program.header(method);
    RegionMap theta;
    for (Region* region : method.signatureRegions)
    {
        theta[region] = program.regions.variable("θ");
    }
    TypeMap types;
    const TypePtr self = method.parameters.front().type;
    const TypePtr target = self->kind == TypeKind::Reference ? self->target : self;
    if (target->kind == TypeKind::Composite && receiver->kind == TypeKind::Composite)
    {
        for (size_t index = 0; index < std::min(target->items.size(), receiver->items.size()); ++index)
        {
            if (target->items[index]->kind == TypeKind::TypeParameter)
            {
                types[nameKey(target->items[index]->name)] = receiver->items[index];
            }
        }
        for (size_t index = 0; index < std::min(target->regions.size(), receiver->regions.size()); ++index)
        {
            theta[target->regions[index]] = receiver->regions[index];
        }
    }
    const std::vector<Region*> receiverRegions = regionsOf(receiver);
    const auto among = [&receiverRegions](Region* region)
    { return std::find(receiverRegions.begin(), receiverRegions.end(), region) != receiverRegions.end(); };
    const auto mapped = [&theta](Region* region)
    {
        const auto found = theta.find(region);
        return found == theta.end() ? region : found->second;
    };
    for (const Contract& contract : method.contract)
    {
        Region* large = mapped(contract.large);
        Region* small = mapped(contract.small);
        if (among(large) && small->kind == RegionKind::Variable)
        {
            theta[contract.small] = large;
        }
        else if (among(small) && large->kind == RegionKind::Variable)
        {
            theta[contract.large] = small;
        }
    }
    return substitute(method.result, theta, &types);
}

void Analysis::bindLoopPattern(const Node* pattern, const Value& value)
{
    if (pattern->kind == Kind::AnyPattern)
    {
        return;
    }
    if (pattern->kind == Kind::NamePattern)
    {
        bindValue(pattern->path.front(), false, value, pattern);
        return;
    }
    if (pattern->kind == Kind::TuplePattern)
    {
        std::vector<TypePtr> types;
        if (value.type->kind == TypeKind::Tuple)
        {
            types = value.type->items;
        }
        else
        {
            types.assign(pattern->items.size(), unknownType(""));
        }
        for (size_t index = 0; index < std::min(pattern->items.size(), types.size()); ++index)
        {
            Value part = make(types[index], pattern->items[index], value.start);
            part.tracked = value.tracked;
            bindLoopPattern(pattern->items[index], part);
        }
    }
}

void Analysis::region(const Node* node)
{
    Region* block = program.regions.make(RegionKind::Block, node->name.value_or("регион блока"), siteOf(node));
    block->hasEnds = true;
    for (Scope* scope : scopes)
    {
        if (scope->region != nullptr)
        {
            block->outer.push_back(scope->region);
        }
    }
    block->depth = scopes.size();
    blocks.push_back(block);
    if (node->device != nullptr)
    {
        evaluate(node->device);
    }
    PointData data;
    data.region = block;
    point(PointKind::RegionStart, siteOf(node), data);
    contexts.push_back(block);
    this->block(node->body, "регион", block);
    contexts.pop_back();
}

void Analysis::through(const Node* node)
{
    PlacePtr target = place(node->value);
    if (target)
    {
        checkWrite(*target, node->value, say("`через` занимает исключительно", "`через` borrows exclusively"));
    }
    if (target && target->root != nullptr)
    {
        PointData data;
        data.place = target;
        point(PointKind::BorrowRegion, siteOf(node->value), data);
    }
    Region* region = nullptr;
    if (target && target->capsuleBase)
    {
        region = capsuleRegion(target->capsuleBase->type);
        if (region == nullptr)
        {
            region = newCapsule(target->capsuleBase->description(), siteOf(node));
        }
    }
    else if (target && target->type->kind == TypeKind::RegValue)
    {
        region = target->root != nullptr && target->path.empty() ? target->root->reg : nullptr;
        if (region == nullptr)
        {
            region = target->type->region;
        }
    }
    else if (target && target->type->kind == TypeKind::Reference && target->type->target->kind == TypeKind::RegValue)
    {
        region = target->type->target->region;
    }
    if (region == nullptr)
    {
        note(node, "через не по региону");
        region = program.regions.make(RegionKind::Value, "?", siteOf(node));
        region->hasEnds = true;
    }
    contexts.push_back(region);
    block(node->body, "через");
    contexts.pop_back();
    if (target && target->root != nullptr && current != nullptr)
    {
        PointData data;
        data.place = target;
        point(PointKind::Read, siteOf(node->value), data);
    }
}

void Analysis::defer(const Node* node)
{
    PointData data;
    data.bindings = consumed(node->value);
    data.expression = node->value;
    point(PointKind::Defer, siteOf(node), data);
    scopes.back()->deferred.push_back(node->value);
}

std::vector<Binding*> Analysis::consumed(const Node* expression)
{
    std::vector<Binding*> result;
    if (expression->kind == Kind::Call && expression->function->kind == Kind::Member)
    {
        const Node* receiver = expression->function->object;
        if (receiver->kind == Kind::Name)
        {
            Binding* binding = findBinding(*receiver->name);
            if (binding != nullptr && (binding->linear || binding->type->kind == TypeKind::RegValue))
            {
                if (Ordered<FunctionDecl*>* methods = program.methodsOf(binding->type))
                {
                    if (FunctionDecl** method = methods->find(nameKey(*expression->function->name)))
                    {
                        program.header(**method);
                        if (!(*method)->parameters.empty() && (*method)->parameters.front().form == "сам")
                        {
                            result.push_back(binding);
                        }
                    }
                }
            }
        }
    }
    if (expression->kind == Kind::Call)
    {
        for (const Node* argument : expression->items)
        {
            if (argument->kind == Kind::Name)
            {
                Binding* binding = findBinding(*argument->name);
                if (binding != nullptr && binding->linear)
                {
                    result.push_back(binding);
                }
            }
        }
    }
    return result;
}

void Analysis::spawn(const Node* node)
{
    const Node* call = node->value;
    if (call->kind != Kind::Call)
    {
        note(node, "запуск не вызова");
        evaluate(call);
        return;
    }
    inSpawn = true;
    evaluate(call, nullptr, "запуск");
    inSpawn = false;
    point(PointKind::Spawn, siteOf(node));
}

TypePtr Analysis::resolveType(const Node* node, const std::string& role)
{
    TypeScope scope{unit, typeArguments, nullptr};
    try
    {
        return program.resolveType(node, scope,
            [this, role](const std::string&, const std::optional<std::string>&, Site site)
        { return program.regions.variable(role, std::move(site)); });
    }
    catch (const ProgramError& failure)
    {
        note(node, "тип: " + failure.message);
        return unknownType("тип");
    }
}

Value Analysis::evaluateForMatch(const Node* node)
{
    const bool placeLike = node->kind == Kind::Name || node->kind == Kind::Member || node->kind == Kind::Index
        || (node->kind == Kind::Prefix && node->op == "*");
    if (placeLike)
    {
        if (PlacePtr found = place(node))
        {
            if (found->root != nullptr)
            {
                PointData data;
                data.place = found;
                point(PointKind::Read, siteOf(node), data);
            }
            Value value = make(found->type, node, currentNumber());
            value.place = found;
            value.tracked = found->root != nullptr && found->path.empty() ? found->root->tracks : false;
            value.readOnly = found->readOnly;
            return value;
        }
    }
    return evaluate(node);
}

std::vector<std::tuple<std::string, Value, bool>> Analysis::patternBindings(const Node* pattern, const Value& value)
{
    std::vector<std::tuple<std::string, Value, bool>> result;
    collectBindings(pattern, value.type, value, result, matchMode(value));
    return result;
}

std::tuple<std::string, Region*, bool> Analysis::matchMode(const Value& value)
{
    if (value.type->kind == TypeKind::Reference)
    {
        if (value.tracked && value.type->mutableAccess)
        {
            return {"ссылка", value.type->region, true};
        }
        if (linear(value.type->target))
        {
            return {"ссылка", value.type->region, value.type->mutableAccess};
        }
        return {"копия_чтение", value.type->region, false};
    }
    if (value.place && !value.place->tracked)
    {
        return {"копия_чтение", value.place->region, false};
    }
    if (value.place)
    {
        return {"значение_места", nullptr, false};
    }
    return {"значение", nullptr, false};
}

void Analysis::collectBindings(const Node* pattern, TypePtr type, const Value& value,
    std::vector<std::tuple<std::string, Value, bool>>& into, const std::tuple<std::string, Region*, bool>& mode,
    bool top)
{
    if (top)
    {
        while (type->kind == TypeKind::Reference)
        {
            type = type->target;
        }
    }
    switch (pattern->kind)
    {
    case Kind::AnyPattern:
    case Kind::LiteralPattern:
        return;
    case Kind::OrPattern:
        for (const Node* alternative : pattern->items)
        {
            collectBindings(alternative, type, value, into, mode, false);
        }
        return;
    case Kind::MutPattern:
        into.emplace_back(*pattern->name, bindingValue(type, value, pattern, mode), true);
        return;
    case Kind::TuplePattern:
    {
        std::vector<TypePtr> types;
        if (type->kind == TypeKind::Tuple)
        {
            types = type->items;
        }
        else
        {
            types.assign(pattern->items.size(), unknownType(""));
        }
        for (size_t index = 0; index < std::min(pattern->items.size(), types.size()); ++index)
        {
            collectBindings(pattern->items[index], types[index], value, into, mode, false);
        }
        return;
    }
    case Kind::NamePattern:
    {
        if (pattern->path.size() == 1 && leadingLowercase(pattern->path.front()) && !pattern->hasArguments
            && !pattern->hasFields)
        {
            into.emplace_back(pattern->path.front(), bindingValue(type, value, pattern, mode), false);
            return;
        }
        const std::vector<TypePtr> fields = variantFields(type, pattern->path.back());
        if (pattern->hasArguments)
        {
            for (size_t index = 0; index < pattern->labeled.size(); ++index)
            {
                const TypePtr fieldType = index < fields.size() ? fields[index] : unknownType("поле");
                collectBindings(pattern->labeled[index].value, fieldType, value, into, mode, false);
            }
        }
        if (pattern->hasFields && type->kind == TypeKind::Composite)
        {
            for (const Labeled& field : pattern->named)
            {
                TypePtr fieldType = fieldOf(type, *field.label);
                if (!fieldType)
                {
                    fieldType = unknownType("поле");
                }
                if (field.value == nullptr)
                {
                    into.emplace_back(*field.label, bindingValue(fieldType, value, pattern, mode), false);
                }
                else
                {
                    collectBindings(field.value, fieldType, value, into, mode, false);
                }
            }
        }
        return;
    }
    default:
        return;
    }
}

std::vector<TypePtr> Analysis::variantFields(const TypePtr& type, const std::string& name)
{
    std::vector<TypePtr> result;
    if (type->kind == TypeKind::Optional)
    {
        if (nameKey(name) == nameKey("Есть"))
        {
            result.push_back(type->target);
        }
        return result;
    }
    if (type->kind == TypeKind::Composite)
    {
        if (const std::optional<VariantFields> fields = variantOf(type, name))
        {
            for (const auto& [label, field] : *fields)
            {
                result.push_back(field);
            }
        }
    }
    return result;
}

Value Analysis::bindingValue(
    const TypePtr& type, const Value& value, const Node* pattern, const std::tuple<std::string, Region*, bool>& mode)
{
    const auto& [kind, region, mutableAccess] = mode;
    if (kind == "ссылка")
    {
        Value result = make(referenceType(mutableAccess, region, type), pattern, value.start);
        result.tracked = true;
        return result;
    }
    if (kind == "копия_чтение")
    {
        Value result = make(type, pattern, value.start);
        result.readOnly = containsMutable(type);
        result.fromCopy = true;
        return result;
    }
    Value result = make(type, pattern, value.start);
    if (linear(type))
    {
        result.place = value.place;
    }
    return result;
}

PlacePtr Analysis::place(const Node* node)
{
    switch (node->kind)
    {
    case Kind::Paren:
        return place(node->value);
    case Kind::Name:
    {
        Binding* binding = findBinding(*node->name);
        if (binding == nullptr)
        {
            return temporaryPlace(node);
        }
        if (binding->capture != nullptr)
        {
            markCapture(binding, "чтение");
            PointData data;
            data.place = makePlace(binding, {}, binding->type, true, nullptr, false, node);
            point(PointKind::Read, siteOf(node), data);
            return makePlace(binding, {Step{Step::Kind::Deref, {}}}, binding->type->target, false, binding->capture,
                binding->mutableOutside, node, {binding->capture});
        }
        return makePlace(
            binding, {}, binding->type, true, nullptr, binding->mutableAccess, node, {}, binding->readOnly);
    }
    case Kind::Member:
    {
        if (pathNotValue(node->object))
        {
            return temporaryPlace(node);
        }
        PlacePtr base = place(node->object);
        if (!base)
        {
            return nullptr;
        }
        base = dereference(base, node->object);
        const TypePtr type = base->type;
        TypePtr field = fieldType(type, *node->name, node);
        std::vector<Step> path = extended(base->path, {Step{Step::Kind::Field, *node->name}});
        if (!capsuleRegions(field).empty())
        {
            Region* support = base->pathRegions.empty() ? nullptr : base->pathRegions.back();
            field = placeCapsules(*base, path, field, siteOf(node), support);
        }
        PlacePtr result = makePlace(base->root, path, field, base->tracked, base->region, base->writable, node,
            base->pathRegions, base->readOnly, base->viaShared);
        if (type->kind == TypeKind::Composite && type->decl->regionField
            && nameKey(*type->decl->regionField) == nameKey(*node->name))
        {
            result->capsuleBase = base;
            result->capsuleDecl = type->decl;
        }
        return result;
    }
    case Kind::Index:
    {
        if (node->index->kind == Kind::Range)
        {
            return temporaryPlace(node);
        }
        evaluate(node->index);
        PlacePtr base = place(node->object);
        if (!base)
        {
            return nullptr;
        }
        base = dereference(base, node->object);
        const TypePtr type = base->type;
        if (type->kind == TypeKind::Array)
        {
            return makePlace(base->root, extended(base->path, {Step{Step::Kind::Index, {}}}), type->target,
                base->tracked, base->region, base->writable, node, base->pathRegions, base->readOnly, base->viaShared);
        }
        if (type->kind == TypeKind::Composite && type->decl->name == "Массив" && type->decl->unit == program.prelude)
        {
            const TypePtr buffer = fieldOf(type, "элементы");
            if (buffer && buffer->kind == TypeKind::Slice)
            {
                if (base->root != nullptr)
                {
                    PointData data;
                    data.place = base;
                    point(PointKind::Read, siteOf(node->object), data);
                }
                std::vector<Region*> regions = base->pathRegions;
                regions.push_back(buffer->region);
                return makePlace(base->root,
                    extended(base->path,
                        {Step{Step::Kind::Field, "элементы"}, Step{Step::Kind::Slice, {}},
                            Step{Step::Kind::Index, {}}}),
                    buffer->target, false, buffer->region, buffer->mutableAccess && !base->viaShared, node, regions,
                    base->readOnly, base->viaShared || !buffer->mutableAccess);
            }
        }
        if (type->kind == TypeKind::Slice)
        {
            if (base->root != nullptr)
            {
                PointData data;
                data.place = base;
                point(PointKind::Read, siteOf(node->object), data);
            }
            std::vector<Region*> regions = base->pathRegions;
            regions.push_back(type->region);
            return makePlace(base->root,
                extended(base->path, {Step{Step::Kind::Slice, {}}, Step{Step::Kind::Index, {}}}), type->target, false,
                type->region, type->mutableAccess, node, regions, base->readOnly, !type->mutableAccess);
        }
        note(node, "индекс " + show(type));
        return makePlace(nullptr, {}, unknownType("индекс"), false, nullptr, true, node);
    }
    case Kind::Prefix:
        if (node->op == "*")
        {
            PlacePtr base = place(node->operand);
            if (!base)
            {
                return nullptr;
            }
            return dereference(base, node->operand, true);
        }
        return temporaryPlace(node);
    default:
        return temporaryPlace(node);
    }
}

bool Analysis::pathNotValue(const Node* node)
{
    if (node->kind == Kind::Name)
    {
        if (findBinding(*node->name) != nullptr)
        {
            return false;
        }
        return unit->imports.contains(nameKey(*node->name)) || findType(*node->name) != nullptr;
    }
    if (node->kind == Kind::Call)
    {
        return pathNotValue(node->function) && looksLikeType(node);
    }
    if (node->kind == Kind::Member)
    {
        return pathNotValue(node->object) && !moduleFunction(node);
    }
    return false;
}

bool Analysis::moduleFunction(const Node* node)
{
    if (node->object->kind == Kind::Name && findBinding(*node->object->name) == nullptr)
    {
        if (Unit** target = unit->imports.find(nameKey(*node->object->name)))
        {
            const std::string key = nameKey(*node->name);
            return (*target)->functions.contains(key) || (*target)->constants.contains(key);
        }
    }
    return false;
}

bool Analysis::looksLikeType(const Node* node)
{
    try
    {
        return program.looksLikeType(node, unit);
    }
    catch (const ProgramError&)
    {
        return false;
    }
}

TypeDecl* Analysis::findType(const std::string& name)
{
    const std::string key = nameKey(name);
    if (TypeDecl** decl = unit->types.find(key))
    {
        return *decl;
    }
    if (TypeDecl** decl = program.prelude->types.find(key))
    {
        return *decl;
    }
    return nullptr;
}

PlacePtr Analysis::temporaryPlace(const Node* node)
{
    const Value value = evaluate(node);
    if (value.place)
    {
        return value.place;
    }
    Binding* binding = newBinding("временное", value.type, true, node, scopes.back(), true);
    binding->tracks = value.tracked;
    if (value.type->kind == TypeKind::RegValue)
    {
        binding->reg = value.type->region;
    }
    account(binding);
    PointData data;
    data.binding = binding;
    hold(value, point(PointKind::Define, siteOf(node), data)->number);
    return makePlace(binding, {}, value.type, true, nullptr, true, node);
}

PlacePtr Analysis::dereference(PlacePtr base, const Node* node, bool explicitly)
{
    TypePtr type = base->type;
    if (type->kind != TypeKind::Reference)
    {
        if (explicitly)
        {
            note(node, "разыменование " + show(type));
        }
        return base;
    }
    while (type->kind == TypeKind::Reference)
    {
        if (base->root != nullptr)
        {
            PointData data;
            data.place = base;
            data.through = true;
            point(PointKind::Read, siteOf(node), data);
        }
        const bool tracked = linear(type->target) && base->root != nullptr;
        std::vector<Region*> chain = base->pathRegions;
        chain.push_back(type->region);
        std::vector<Step> path = extended(base->path, {Step{Step::Kind::Deref, {}}});
        TypePtr target = type->target;
        if (!capsuleRegions(target).empty())
        {
            target = placeCapsules(*base, path, target, siteOf(node), type->region);
        }
        base = makePlace(base->root, path, target, tracked, type->region, type->mutableAccess, node, chain,
            base->readOnly, base->viaShared || !type->mutableAccess);
        type = target;
        if (explicitly)
        {
            break;
        }
    }
    return base;
}

TypePtr Analysis::fieldType(const TypePtr& type, const std::string& name, const Node* node)
{
    if (type->kind == TypeKind::Composite)
    {
        if (const TypePtr field = fieldOf(type, name))
        {
            return field;
        }
    }
    if ((type->kind == TypeKind::Slice || type->kind == TypeKind::Array) && name == "длина")
    {
        return sizeType();
    }
    if (type->kind == TypeKind::Simple && type->name.starts_with("вектор")
        && (name == "х" || name == "у" || name == "з"))
    {
        const size_t slash = type->name.find('/');
        return simpleType(slash != std::string::npos ? type->name.substr(slash + 1) : "в32");
    }
    if (type->kind == TypeKind::Simple)
    {
        return simpleType("поле");
    }
    note(node, "поле " + name + " у " + show(type));
    return unknownType("поле");
}

std::vector<Note> Analysis::pinNote(TypePtr type)
{
    while (!(type && type->kind == TypeKind::Composite && type->decl->pinnedExplicit))
    {
        TypePtr next;
        if (type && type->kind == TypeKind::Composite)
        {
            std::vector<TypePtr> parts;
            for (const auto& [name, field] : type->decl->fields)
            {
                parts.push_back(fieldOf(type, name));
            }
            for (const auto& [name, fields] : type->decl->variants)
            {
                for (const auto& [label, field] : variantOf(type, name).value_or(VariantFields{}))
                {
                    parts.push_back(field);
                }
            }
            for (const TypePtr& part : parts)
            {
                if (pinned(part))
                {
                    next = part;
                    break;
                }
            }
        }
        else if (type && (type->kind == TypeKind::Optional || type->kind == TypeKind::Array))
        {
            next = type->target;
        }
        if (!next)
        {
            return {};
        }
        type = next;
    }
    const TypeDecl* decl = type->decl;
    if (!decl->node->nameToken || decl->unit != unit)
    {
        return {};
    }
    return {Note{siteOf(*decl->node->nameToken),
        say("тип `", "type `") + decl->name + say("` закреплён", "` is pinned"), decl->unit}};
}

void Analysis::overwriteCapsuleByReference(const Place& target, const Node* node)
{
    error(siteOf(node), 418,
        say("капсула `", "capsule `") + target.description(program.english())
            + say("` перезаписана через ссылку вместе со своим полем `Рег`: ссылки в её арену пережили бы её; целиком "
                  "капсулу меняет только владелец места",
                "` is overwritten through a reference together with its `Рег` field: references into its arena would "
                "outlive it; only the owner of the place replaces a capsule as a whole"));
}

PlacePtr Analysis::breakCapsule(const PlacePtr& target, const Node* node, const std::string& action)
{
    if (!target->capsuleBase)
    {
        return target;
    }
    const TypeDecl* decl = target->capsuleDecl;
    error(siteOf(node), 418,
        say("поле `", "field `") + decl->regionField.value_or("") + say("` капсулы `", "` of capsule `") + decl->name
            + "` " + action
            + say(": иначе поля пережили бы свою арену; капсулу потребляют целиком",
                ": otherwise the fields would outlive their arena; a capsule is consumed as a whole"));
    return target->capsuleBase;
}

Value Analysis::read(PlacePtr target, const Node* node, const std::string& mode)
{
    if (mode == "значение")
    {
        target = breakCapsule(target, node, say("перемещено отдельно", "is moved separately"));
    }
    const TypePtr type = target->type;
    if (mode == "значение" && pinned(type))
    {
        error(siteOf(node), 420,
            say("закреплённое значение `", "pinned value `") + target->description(program.english())
                + say("` нельзя переместить или скопировать: его адрес мог где-то сохраниться; передают ссылку, новое "
                      "создают на месте",
                    "` cannot be moved or copied: its address may have been stored; pass a reference, create new "
                    "values in place"),
            pinNote(type));
    }
    const bool readOnly = target->readOnly || (target->viaShared && containsMutable(type));
    bool tracked = false;
    if (target->root != nullptr && target->path.empty())
    {
        tracked = target->root->tracks;
    }
    Point* at = nullptr;
    if (mode == "значение" && (linear(type) || type->kind == TypeKind::RegValue))
    {
        PointData data;
        data.place = target;
        data.spawn = inSpawn;
        at = point(PointKind::Move, siteOf(node), data);
        endCapsules(*target, at);
        if (target->root != nullptr && target->root->capture != nullptr)
        {
            markCapture(target->root, "перемещение");
        }
    }
    else
    {
        PointData data;
        data.place = target;
        at = point(PointKind::Read, siteOf(node), data);
    }
    Value value = make(type, node, at->number);
    value.place = target;
    value.tracked = tracked;
    value.readOnly = readOnly;
    return value;
}

bool Analysis::intersects(const Place& first, const Place& second) const
{
    for (size_t index = 0; index < std::min(first.path.size(), second.path.size()); ++index)
    {
        const Step& left = first.path[index];
        const Step& right = second.path[index];
        if (left.kind != right.kind)
        {
            return false;
        }
        if (left.kind == Step::Kind::Field && left.name != right.name)
        {
            return false;
        }
    }
    return true;
}

std::string regionName(const Region* region, bool english)
{
    switch (region->kind)
    {
    case RegionKind::Block:
        return region->name != "регион блока" ? (english ? "region `" : "регион `") + region->name + "`"
                                              : (english ? "the block region" : "регион блока");
    case RegionKind::Value:
        return (english ? "region `" : "регион `") + region->name + "`";
    case RegionKind::Signature:
        if (region->role == "контекст")
        {
            return english ? "the context region" : "регион контекста";
        }
        if (region->role == "результат")
        {
            return english ? "the result region" : "регион результата";
        }
        if (region->role == "захват")
        {
            return (english ? "the capture borrow of `" : "заём захвата `") + region->parameter.value_or("") + "`";
        }
        if (region->parameter && !region->parameter->empty())
        {
            return (english ? "the region of parameter `" : "регион параметра `") + *region->parameter + "`";
        }
        return english ? "a signature region" : "регион сигнатуры";
    case RegionKind::Borrow:
        return (english ? "borrow `" : "заём `") + region->name + "`";
    case RegionKind::Capsule:
        return (english ? "the arena of capsule `" : "арену капсулы `") + region->name + "`";
    case RegionKind::Static:
        return "`статич`";
    case RegionKind::Task:
        return english ? "the task lifetime" : "время жизни задачи";
    default:
        return region->name;
    }
}

}
