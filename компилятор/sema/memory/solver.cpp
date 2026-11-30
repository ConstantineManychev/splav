#include "sema/memory/solver.hpp"

#include "sema/naming.hpp"

#include <algorithm>
#include <deque>

namespace splav::memory
{

namespace
{

constexpr uint8_t NONE = 1;
constexpr uint8_t ALIVE = 2;
constexpr uint8_t MOVED = 4;
constexpr uint8_t DEFERRED = 8;
constexpr uint8_t DEFERRED_EMPTY = 16;

bool arena(const Region* region)
{
    return region->kind == RegionKind::Block || region->kind == RegionKind::Value
        || region->kind == RegionKind::Signature || region->kind == RegionKind::Capsule
        || region->kind == RegionKind::Static;
}

Site causeSite(const Constraint* constraint)
{
    if (constraint->kind == "запись" && constraint->data.place && constraint->data.place->node != nullptr)
    {
        return siteOf(constraint->data.place->node);
    }
    return constraint->site;
}

Site nameSite(const Binding* binding, std::string_view source)
{
    const Node* node = binding->node;
    if (node != nullptr && (node->kind == Kind::Binding || node->kind == Kind::Parameter) && node->nameToken)
    {
        return siteOf(*node->nameToken);
    }
    (void)source;
    return siteOf(node);
}

std::pair<int64_t, int64_t> position(const Site& site)
{
    if (site.node != nullptr)
    {
        return {site.node->line, site.node->column};
    }
    return {0, 0};
}

void setBit(std::vector<uint64_t>& bits, size_t index)
{
    if (bits.size() <= index / 64)
    {
        bits.resize(index / 64 + 1, 0);
    }
    bits[index / 64] |= uint64_t{1} << (index % 64);
}

bool testBit(const std::vector<uint64_t>& bits, size_t index)
{
    return index / 64 < bits.size() && ((bits[index / 64] >> (index % 64)) & 1U) != 0;
}

bool emptyBits(const std::vector<uint64_t>& bits)
{
    return std::all_of(bits.begin(), bits.end(), [](uint64_t word) { return word == 0; });
}

bool mergeBits(std::vector<uint64_t>& into, const std::vector<uint64_t>& from)
{
    if (into.size() < from.size())
    {
        into.resize(from.size(), 0);
    }
    bool changed = false;
    for (size_t index = 0; index < from.size(); ++index)
    {
        const uint64_t merged = into[index] | from[index];
        changed = changed || merged != into[index];
        into[index] = merged;
    }
    return changed;
}

}

const Constraint* RegionTable::find(Region* region) const
{
    const auto found = index.find(region);
    return found == index.end() ? nullptr : items[found->second].second;
}

bool RegionTable::contains(Region* region) const
{
    return index.contains(region);
}

void RegionTable::set(Region* region, const Constraint* constraint)
{
    if (const auto found = index.find(region); found != index.end())
    {
        items[found->second].second = constraint;
        return;
    }
    index[region] = items.size();
    items.emplace_back(region, constraint);
}

const std::vector<std::pair<Region*, const Constraint*>>& RegionTable::entries() const
{
    return items;
}

RegionTable& Bounds::at(Region* region)
{
    const auto [entry, inserted] = tables.try_emplace(region);
    if (inserted)
    {
        order.push_back(region);
    }
    return entry->second;
}

RegionTable* Bounds::find(Region* region)
{
    const auto found = tables.find(region);
    return found == tables.end() ? nullptr : &found->second;
}

const std::vector<Region*>& Bounds::keys() const
{
    return order;
}

Solver::Solver(Analysis& analysed, Findings& reports) : analysis(analysed), findings(reports), points(analysed.points)
{
    for (Binding* binding : analysis.bindings)
    {
        byNumber[binding->number] = binding;
    }
}

Binding* Solver::bindingOf(uint64_t number) const
{
    const auto found = byNumber.find(number);
    return found == byNumber.end() ? nullptr : found->second;
}

void Solver::error(Site site, uint16_t code, std::string message, std::vector<Note> notes)
{
    findings.items.push_back(Finding{analysis.unit, std::move(site), code, std::move(message), std::move(notes), {}});
}

std::string Solver::say(std::string_view russian, std::string_view english) const
{
    return analysis.program.say(russian, english);
}

std::string Solver::nameOf(const Region* named) const
{
    return regionName(named, analysis.program.english());
}

std::string Solver::firstLine(const Site& site) const
{
    if (site.node != nullptr)
    {
        const std::string whole = analysis.text(site.node);
        return whole.substr(0, whole.find('\n'));
    }
    return site.token ? site.token->text : "";
}

std::vector<Contract> Solver::run()
{
    liveness();
    regionValues();
    bounds();
    checkStatic();
    checkEnds();
    checkConflicts();
    checkBranches();
    linearity();
    return contract;
}

void Solver::liveness()
{
    const size_t count = points.size();
    uses.assign(count, {});
    definitions.assign(count, {});
    for (Point* at : points)
    {
        if (at->kind == PointKind::Define || at->kind == PointKind::Declare)
        {
            definitions[at->number].insert(at->data.binding);
        }
        if (at->data.place && at->data.place->root != nullptr && isAccess(at->kind))
        {
            uses[at->number].insert(at->data.place->root);
        }
    }
    std::vector<std::set<Binding*>> live(count);
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (auto at = points.rbegin(); at != points.rend(); ++at)
        {
            std::set<Binding*> out;
            for (Point* next : (*at)->next)
            {
                out.insert(live[next->number].begin(), live[next->number].end());
            }
            std::set<Binding*> fresh = uses[(*at)->number];
            for (Binding* binding : out)
            {
                if (!definitions[(*at)->number].contains(binding))
                {
                    fresh.insert(binding);
                }
            }
            if (fresh != live[(*at)->number])
            {
                live[(*at)->number] = std::move(fresh);
                changed = true;
            }
        }
    }
    for (size_t number = 0; number < count; ++number)
    {
        for (Binding* binding : live[number])
        {
            alive[binding].insert(number);
        }
    }
}

void Solver::regionValues()
{
    for (Binding* binding : analysis.bindings)
    {
        const auto found = alive.find(binding);
        if (found == alive.end() || found->second.empty())
        {
            continue;
        }
        for (Region* region : regionsOf(binding->type))
        {
            Bits& bits = values[region];
            for (size_t number : found->second)
            {
                setBit(bits, number);
            }
        }
    }
    for (const Range& range : analysis.ranges)
    {
        if (range.end >= range.start)
        {
            Bits& bits = values[range.region];
            for (size_t number = range.start; number <= range.end; ++number)
            {
                setBit(bits, number);
            }
        }
    }
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (const Constraint& constraint : analysis.constraints)
        {
            const auto small = values.find(constraint.small);
            if (small == values.end() || emptyBits(small->second))
            {
                continue;
            }
            const Bits copy = small->second;
            if (mergeBits(values[constraint.large], copy))
            {
                changed = true;
            }
        }
    }
}

bool Solver::inValues(Region* region, size_t at) const
{
    const auto found = values.find(region);
    return found != values.end() && testBit(found->second, at);
}

void Solver::bounds()
{
    std::vector<const Constraint*> usable;
    for (const Constraint& constraint : analysis.constraints)
    {
        if (constraint.kind != "опора")
        {
            usable.push_back(&constraint);
        }
    }
    for (const Constraint* constraint : usable)
    {
        if (constraint->small->concrete())
        {
            RegionTable& table = lower.at(constraint->large);
            if (!table.contains(constraint->small))
            {
                table.set(constraint->small, constraint);
            }
        }
        if (constraint->large->concrete())
        {
            RegionTable& table = upper.at(constraint->small);
            if (!table.contains(constraint->large))
            {
                table.set(constraint->large, constraint);
            }
        }
    }
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (const Constraint* constraint : usable)
        {
            if (RegionTable* below = lower.find(constraint->small))
            {
                const auto entries = below->entries();
                for (const auto& [region, cause] : entries)
                {
                    RegionTable& target = lower.at(constraint->large);
                    if (!target.contains(region))
                    {
                        target.set(region, constraint);
                        changed = true;
                    }
                }
            }
            if (RegionTable* above = upper.find(constraint->large))
            {
                const auto entries = above->entries();
                for (const auto& [region, cause] : entries)
                {
                    RegionTable& target = upper.at(constraint->small);
                    if (!target.contains(region))
                    {
                        target.set(region, constraint);
                        changed = true;
                    }
                }
            }
        }
    }
}

std::vector<const Constraint*> Solver::chain(Region* from, Region* to)
{
    std::vector<const Constraint*> result;
    Region* current = from;
    std::set<Region*> seen;
    while (current != to && !seen.contains(current))
    {
        seen.insert(current);
        RegionTable* table = lower.find(current);
        const Constraint* constraint = table != nullptr ? table->find(to) : nullptr;
        if (constraint == nullptr)
        {
            break;
        }
        result.push_back(constraint);
        current = constraint->small;
    }
    return result;
}

bool Solver::knownFact(Region* large, Region* small)
{
    if (large == small)
    {
        return true;
    }
    std::set<Region*> reachable{large};
    std::vector<Region*> queue{large};
    while (!queue.empty())
    {
        Region* region = queue.back();
        queue.pop_back();
        for (const auto& [first, second] : analysis.known)
        {
            if (first == region && !reachable.contains(second))
            {
                reachable.insert(second);
                queue.push_back(second);
            }
        }
    }
    return reachable.contains(small);
}

std::optional<bool> Solver::statically(Region* large, Region* small)
{
    if (large == small || large->kind == RegionKind::Static)
    {
        return true;
    }
    if (small->kind == RegionKind::Capsule)
    {
        return small->source == large;
    }
    if (small->kind == RegionKind::Object)
    {
        return large->kind != RegionKind::Borrow && large->kind != RegionKind::Task;
    }
    if (small->kind == RegionKind::Static || small->kind == RegionKind::Task || large->kind == RegionKind::Task)
    {
        return false;
    }
    if (large->kind == RegionKind::Capsule)
    {
        return large->support != nullptr || small->kind == RegionKind::Block || small->kind == RegionKind::Value
            || small->kind == RegionKind::Borrow;
    }
    if (large->kind == RegionKind::Borrow && small->kind == RegionKind::Borrow)
    {
        return true;
    }
    if (large->kind == RegionKind::Signature)
    {
        if (small->kind == RegionKind::Block || small->kind == RegionKind::Value || small->kind == RegionKind::Borrow)
        {
            return true;
        }
        return std::nullopt;
    }
    if (large->kind == RegionKind::Block)
    {
        if (small->kind == RegionKind::Block)
        {
            return std::find(small->outer.begin(), small->outer.end(), large) != small->outer.end();
        }
        if (small->kind == RegionKind::Borrow)
        {
            const Binding* root = small->place->root;
            return root != nullptr && std::find(root->blocks.begin(), root->blocks.end(), large) != root->blocks.end();
        }
        return false;
    }
    return false;
}

bool Solver::own(Region* region) const
{
    if (region->kind != RegionKind::Signature)
    {
        return false;
    }
    const std::vector<Region*>& regions = analysis.function.signatureRegions;
    return std::find(regions.begin(), regions.end(), region) != regions.end() || region == analysis.function.context;
}

void Solver::checkStatic()
{
    std::set<std::pair<std::pair<int64_t, int64_t>, uint64_t>> reported;
    const std::vector<Region*> keys = lower.keys();
    for (Region* large : keys)
    {
        if (!large->concrete())
        {
            continue;
        }
        std::vector<Region*> smalls;
        for (const auto& [region, cause] : lower.find(large)->entries())
        {
            smalls.push_back(region);
        }
        for (Region* small : smalls)
        {
            Region* anchor = large;
            if (large->kind == RegionKind::Capsule && large->support != nullptr && small->kind != RegionKind::Capsule)
            {
                anchor = large->support;
                if (!anchor->concrete())
                {
                    continue;
                }
            }
            const std::optional<bool> outcome = statically(anchor, small);
            if (outcome.value_or(false))
            {
                continue;
            }
            if (!outcome)
            {
                const bool task = small->kind == RegionKind::Task || small->kind == RegionKind::Static;
                if (own(anchor) && (own(small) || task) && !knownFact(anchor, small))
                {
                    const std::vector<const Constraint*> cause = chain(large, small);
                    std::vector<const Constraint*> keeping;
                    for (const Constraint* constraint : cause)
                    {
                        if (constraint->kind == "запись" || constraint->kind == "возврат" || constraint->kind == "поле"
                            || constraint->kind == "хранимость" || constraint->kind == "выделение")
                        {
                            keeping.push_back(constraint);
                        }
                    }
                    const std::vector<const Constraint*>& candidates = keeping.empty() ? cause : keeping;
                    const Constraint* main = nullptr;
                    for (const Constraint* candidate : candidates)
                    {
                        if (main == nullptr || position(causeSite(candidate)) > position(causeSite(main)))
                        {
                            main = candidate;
                        }
                    }
                    contract.push_back(Contract{anchor, small, main != nullptr ? causeSite(main) : Site{},
                        main != nullptr ? analysis.unit : nullptr});
                }
                continue;
            }
            const std::vector<const Constraint*> path = chain(large, small);
            if (path.empty())
            {
                continue;
            }
            const Constraint* main = nullptr;
            for (const Constraint* candidate : path)
            {
                if (main == nullptr)
                {
                    main = candidate;
                    continue;
                }
                const auto key = std::make_pair(position(candidate->site), -static_cast<int64_t>(candidate->number));
                const auto best = std::make_pair(position(main->site), -static_cast<int64_t>(main->number));
                if (key > best)
                {
                    main = candidate;
                }
            }
            const auto key = std::make_pair(position(main->site), large->number);
            if (reported.contains(key))
            {
                continue;
            }
            reported.insert(key);
            reportStatic(anchor, small, path, main);
        }
    }
}

void Solver::reportStatic(
    Region* large, Region* small, const std::vector<const Constraint*>& path, const Constraint* main)
{
    const Site site = main->site;
    failed.insert(large);
    failed.insert(small);
    FunctionDecl* mainFunction = main->data.present ? main->data.function : nullptr;
    const Constraint* contractCause = nullptr;
    for (const Constraint* constraint : path)
    {
        if (constraint->kind == "контракт" && (mainFunction == nullptr || constraint->data.function == mainFunction))
        {
            contractCause = constraint;
            break;
        }
    }
    std::vector<Note> notes;
    if (small->kind == RegionKind::Task)
    {
        const std::string what = large->kind == RegionKind::Borrow
            ? say("ссылкой на локальное место `", "a reference to local place `") + large->name + "`"
            : say("ссылкой в ", "a reference into ") + nameOf(large);
        error(site, 415,
            "`" + firstLine(site) + say("` уходит в задачу со ", "` escapes into a task with ") + what
                + say(": аргументы `запуск` не держат ни заёмов, ни ссылок в арены",
                    ": `запуск` arguments hold neither borrows nor references into arenas"),
            notes);
        return;
    }
    if (large->kind == RegionKind::Borrow && small->kind == RegionKind::Object)
    {
        const Constraint* object = nullptr;
        const Constraint* field = nullptr;
        for (const Constraint* constraint : path)
        {
            if (object == nullptr && constraint->kind == "объект")
            {
                object = constraint;
            }
            if (field == nullptr && constraint->kind == "поле" && constraint->site.node != nullptr)
            {
                field = constraint;
            }
        }
        const std::string name =
            object != nullptr && object->data.typeDecl != nullptr ? object->data.typeDecl->name : "?";
        const Site anchor = field != nullptr ? field->site : (object != nullptr ? object->site : site);
        error(anchor, 402,
            say("ссылка на локальное место `", "reference to local place `") + large->name
                + say("` уходит в `", "` escapes into `") + name
                + say("`: ссылки на стековые и линейные значения держат только `[Кадровый]`-структуры (§4.4)",
                    "`: only `[Кадровый]` structs hold references to stack and linear values (§4.4)"),
            notes);
        return;
    }
    if (large->kind == RegionKind::Borrow)
    {
        const Binding* root = large->place->root;
        if (small->kind == RegionKind::Signature && small->role == "результат")
        {
            for (const Constraint* constraint : path)
            {
                if (constraint->kind == "возврат")
                {
                    if (constraint->data.present && constraint->data.returnNode != nullptr)
                    {
                        notes.push_back(Note{siteOf(constraint->data.returnNode->firstToken(analysis.source)),
                            say("возвращается здесь", "returned here"), nullptr});
                    }
                    break;
                }
            }
            const std::string explanation = root != nullptr && root->fromCopy
                ? say(": поля варианта, прочитанные через ссылку, связываются копией (§4.4)",
                      ": variant fields read through a reference are bound by copy (§4.4)")
                : "";
            error(large->site.node != nullptr ? large->site : site, 405,
                say("ссылка на локальное место `", "reference to local place `") + large->name
                    + say("` покидает функцию", "` leaves the function") + explanation,
                notes);
            return;
        }
        std::string reason;
        if (contractCause != nullptr)
        {
            FunctionDecl* callee = contractCause->data.function;
            reason = ": `" + callee->fullName() + say("` сохраняет её там", "` stores it there");
            if (contractCause->data.reason.node != nullptr)
            {
                notes.push_back(Note{contractCause->data.reason,
                    "`" + callee->fullName() + say("` сохраняет ссылку здесь", "` stores the reference here"),
                    callee->unit});
            }
        }
        error(site, 402,
            say("ссылка на локальное место `", "reference to local place `") + large->name
                + say("` уходит в ", "` escapes into ") + nameOf(small) + reason,
            notes);
        return;
    }
    if (small->kind == RegionKind::Capsule)
    {
        error(site, 401,
            say("ссылка в ", "a reference into ") + nameOf(large) + say(" попадает в ", " gets into ") + nameOf(small)
                + say(": капсула замкнута — её поля указывают только в её арену или в `статич`",
                    ": a capsule is closed — its fields point only into its arena or into `статич`"),
            notes);
        return;
    }
    if (large->kind == RegionKind::Capsule)
    {
        error(site, 401,
            say("ссылка в ", "a reference into ") + nameOf(large) + say(" уходит в ", " escapes into ") + nameOf(small)
                + say(": снаружи арена капсулы жива только пока капсулу заимствуют",
                    ": outside, a capsule's arena lives only while the capsule is borrowed"),
            notes);
        return;
    }
    if (large->kind == RegionKind::Block && small->kind == RegionKind::Signature)
    {
        error(site, 403,
            say("ссылка в ", "a reference into ") + nameOf(large)
                + say(" покидает блок через ", " leaves the block through ") + nameOf(small),
            notes);
        return;
    }
    std::vector<const Constraint*> bindingCauses;
    for (const Constraint* constraint : path)
    {
        if (constraint->kind == "привязка" && constraint->data.present)
        {
            bindingCauses.push_back(constraint);
        }
    }
    if (!bindingCauses.empty())
    {
        const Binding* first = bindingCauses.front()->data.binding;
        notes.push_back(Note{nameSite(first, analysis.source),
            "`" + first->name + say("` указывает в ", "` points into ") + nameOf(large), nullptr});
        const Binding* last = bindingCauses.back()->data.binding;
        if (last != first)
        {
            notes.push_back(Note{nameSite(last, analysis.source),
                "`" + last->name + say("` указывает в ", "` points into ") + nameOf(small), nullptr});
        }
    }
    std::string reason;
    if (contractCause != nullptr)
    {
        FunctionDecl* callee = contractCause->data.function;
        const auto& [pairLarge, pairSmall] = contractCause->data.pair;
        const std::optional<std::string> firstName = pairLarge != nullptr ? pairLarge->parameter : std::nullopt;
        const std::optional<std::string> secondName = pairSmall != nullptr ? pairSmall->parameter : std::nullopt;
        if (firstName && secondName && !firstName->empty() && !secondName->empty() && *firstName != *secondName)
        {
            reason = ": `" + callee->fullName() + say("` связывает регионы `", "` ties regions `") + *secondName
                + say("` и `", "` and `") + *firstName + "`";
        }
        else
        {
            reason = ": `" + callee->fullName()
                + say("` связывает регионы своих параметров", "` ties the regions of its parameters");
        }
        if (contractCause->data.reason.node != nullptr)
        {
            notes.push_back(Note{contractCause->data.reason,
                say("здесь `", "here `") + callee->fullName()
                    + say("` связывает регионы параметров", "` ties the regions of its parameters"),
                callee->unit});
        }
    }
    error(
        site, 401, nameOf(large) + say(" живёт меньше, чем ", " lives shorter than ") + nameOf(small) + reason, notes);
}

std::optional<std::pair<Binding*, std::vector<const Constraint*>>> Solver::culprit(Region* region, size_t at)
{
    std::unordered_map<Region*, const Constraint*> reachable{{region, nullptr}};
    std::deque<Region*> queue{region};
    while (!queue.empty())
    {
        Region* current = queue.front();
        queue.pop_front();
        for (const Constraint& constraint : analysis.constraints)
        {
            if (constraint.large == current && !reachable.contains(constraint.small))
            {
                reachable[constraint.small] = &constraint;
                queue.push_back(constraint.small);
            }
        }
    }
    std::optional<std::pair<Binding*, std::vector<const Constraint*>>> best;
    for (Binding* binding : analysis.bindings)
    {
        const auto found = alive.find(binding);
        if (found == alive.end() || !found->second.contains(at))
        {
            continue;
        }
        for (Region* candidate : regionsOf(binding->type))
        {
            if (!reachable.contains(candidate))
            {
                continue;
            }
            std::vector<const Constraint*> path;
            Region* step = candidate;
            while (reachable[step] != nullptr)
            {
                path.push_back(reachable[step]);
                step = reachable[step]->large;
            }
            if (!best || (binding->temporary < best->first->temporary))
            {
                best = std::make_pair(binding, path);
            }
            break;
        }
    }
    return best;
}

Point* Solver::nextUse(Binding* binding, size_t from)
{
    std::set<size_t> seen;
    std::deque<Point*> queue(points[from]->next.begin(), points[from]->next.end());
    while (!queue.empty())
    {
        Point* at = queue.front();
        queue.pop_front();
        if (seen.contains(at->number))
        {
            continue;
        }
        seen.insert(at->number);
        if (uses[at->number].contains(binding))
        {
            return at;
        }
        if (definitions[at->number].contains(binding))
        {
            continue;
        }
        queue.insert(queue.end(), at->next.begin(), at->next.end());
    }
    return nullptr;
}

void Solver::checkEnds()
{
    for (Region* block : analysis.blocks)
    {
        checkEnd(block, block->ends, 403);
    }
    for (Region* region : analysis.valueRegions)
    {
        checkEnd(region, region->ends, 404);
    }
    for (Region* region : analysis.capsules)
    {
        if (!region->ends.empty())
        {
            checkEnd(region, region->ends, 404);
        }
    }
    std::unordered_map<Binding*, std::vector<size_t>> scopeEnds;
    for (Point* at : points)
    {
        if (at->kind == PointKind::ScopeEnd)
        {
            for (Binding* binding : at->data.bindings)
            {
                scopeEnds[binding].push_back(at->number);
            }
        }
    }
    for (Region* loan : analysis.borrows)
    {
        Binding* root = loan->place->root;
        if (root == nullptr || root->temporary)
        {
            continue;
        }
        checkEnd(loan, scopeEnds[root], 405);
    }
}

void Solver::checkEnd(Region* region, const std::vector<size_t>& ends, uint16_t code)
{
    if (failed.contains(region))
    {
        return;
    }
    for (size_t ending : ends)
    {
        if (!inValues(region, ending))
        {
            continue;
        }
        const auto blamed = culprit(region, ending);
        if (!blamed)
        {
            continue;
        }
        const auto& [binding, path] = *blamed;
        Point* use = nextUse(binding, ending);
        if (use == nullptr || !use->site)
        {
            continue;
        }
        std::vector<Note> notes;
        const Constraint* write = nullptr;
        for (const Constraint* constraint : path)
        {
            if (constraint->kind == "запись" && causeSite(constraint).node != nullptr)
            {
                write = constraint;
                break;
            }
        }
        std::string message;
        if (code == 403)
        {
            if (write != nullptr)
            {
                notes.push_back(Note{causeSite(write),
                    say("сюда записана ссылка в ", "a reference is written here into ") + nameOf(region), nullptr});
            }
            notes.push_back(Note{nameSite(binding, analysis.source),
                say("привязка объявлена вне блока `регион`", "the binding is declared outside the `регион` block"),
                nullptr});
            message = "`" + binding->name
                + say("` используется после конца блока `регион`, а указывает в его регион",
                    "` is used after the end of the `регион` block but points into its region");
        }
        else if (code == 404 && region->kind == RegionKind::Capsule)
        {
            Point* endPoint = points[ending];
            const bool moved = endPoint->kind == PointKind::Move;
            notes.push_back(Note{endPoint->site,
                moved ? say("капсулу перемещают здесь", "the capsule is moved here")
                      : say("капсулу перезаписывают здесь", "the capsule is overwritten here"),
                nullptr});
            message = "`" + binding->name + say("` указывает в ", "` points into ") + nameOf(region)
                + say(", а капсулу уже ", ", but the capsule has already been ")
                + (moved ? say("переместили", "moved") : say("перезаписали", "overwritten"))
                + say(": её арена ушла вместе с ней", ": its arena went with it");
        }
        else if (code == 404)
        {
            Point* endPoint = points[ending];
            if (write != nullptr)
            {
                notes.push_back(Note{causeSite(write),
                    say("сюда записана ссылка в регион", "a reference into the region is written here"), nullptr});
            }
            const std::string action = firstLine(endPoint->site);
            const bool packed = endPoint->site.node != nullptr && endPoint->site.node->kind == Kind::CompoundLiteral;
            notes.push_back(Note{endPoint->site,
                packed ? say("регион ушёл в капсулу здесь", "the region went into a capsule here")
                       : say("регион сброшен здесь", "the region is reset here"),
                nullptr});
            const std::string verb = action.ends_with(".сбросить()") ? say("сбросил", "reset")
                : action.ends_with(".освободить()")                  ? say("освободил", "freed")
                                                                     : say("забрал", "taken");
            if (packed)
            {
                message = "`" + binding->name
                    + say("` указывает в регион, который ушёл в капсулу `",
                        "` points into a region that went into capsule `")
                    + action
                    + say("`: прежние ссылки в него недоступны", "`: earlier references into it are unavailable");
            }
            else
            {
                message = "`" + binding->name + say("` указывает в регион, который `", "` points into a region that `")
                    + action + say("` уже ", "` has already ") + verb;
            }
        }
        else
        {
            notes.push_back(Note{region->site, say("заимствование `", "borrow of `") + region->name + "`", nullptr});
            message = "`" + binding->name + say("` держит заём `", "` holds borrow `") + region->name
                + say("` после конца области `", "` after the end of the scope of `") + region->place->root->name + "`";
        }
        error(use->site, code, message, notes);
        return;
    }
}

void Solver::checkConflicts()
{
    for (Point* at : points)
    {
        if (!isAccess(at->kind))
        {
            continue;
        }
        const PlacePtr& target = at->data.place;
        if (!target || target->root == nullptr)
        {
            continue;
        }
        for (Region* loan : analysis.borrows)
        {
            if (loan->point == at->number || loan->place->root != target->root)
            {
                continue;
            }
            if (!analysis.intersects(*loan->place, *target))
            {
                continue;
            }
            if (at->data.through && loan->place->path.size() > target->path.size())
            {
                continue;
            }
            if (!inValues(loan, at->number))
            {
                continue;
            }
            bool mutableAccess = false;
            if (at->kind == PointKind::Borrow)
            {
                mutableAccess = at->data.borrow->mutableBorrow;
                if (at->data.borrow->point && *at->data.borrow->point < *loan->point)
                {
                    continue;
                }
            }
            else
            {
                mutableAccess = at->kind == PointKind::Move || at->kind == PointKind::Write
                    || at->kind == PointKind::Overwrite || at->kind == PointKind::BorrowRegion;
            }
            if (!(loan->mutableBorrow || mutableAccess))
            {
                continue;
            }
            reportConflict(at, loan);
            break;
        }
    }
}

void Solver::reportConflict(Point* at, Region* loan)
{
    const auto holder = culprit(loan, at->number);
    std::vector<Note> notes{Note{loan->site, say("заимствован здесь", "borrowed here"), nullptr}};
    std::optional<std::string> holderName;
    if (holder)
    {
        Binding* binding = holder->first;
        Point* use = nextUse(binding, at->number);
        if (use != nullptr && use->site)
        {
            notes.push_back(Note{use->site, say("ссылка используется здесь", "the reference is used here"), nullptr});
        }
        if (!binding->temporary)
        {
            holderName = binding->name;
        }
    }
    const Place& target = *at->data.place;
    if (at->kind == PointKind::Move && linear(target.type))
    {
        const std::string who = holderName ? say("ссылка `", "reference `") + *holderName + "`"
                                           : say("ссылка на него", "a reference to it");
        error(at->site, 409,
            "`" + target.description(analysis.program.english())
                + say("` потребляется, пока жива ", "` is consumed while ") + who + say("", " is alive"),
            notes);
        return;
    }
    const std::string kind = loan->mutableBorrow ? say("исключительный ", "exclusive ") : "";
    error(at->site, 407,
        "`" + target.description(analysis.program.english()) + say("` занято: пока жив ", "` is borrowed: while ")
            + kind + say("заём `", "borrow `") + loan->name
            + say("`, к нему обращаются только через держателя", "` is alive, it is accessed only through the holder"),
        notes);
}

void Solver::checkBranches()
{
    std::set<const Node*> reported;
    for (const BranchRequirement& requirement : analysis.branchRequirements)
    {
        std::vector<Region*> sources;
        if (RegionTable* above = upper.find(requirement.region))
        {
            for (const auto& [region, cause] : above->entries())
            {
                if (arena(region))
                {
                    sources.push_back(region);
                }
            }
        }
        if (requirement.region->concrete() && arena(requirement.region))
        {
            sources.push_back(requirement.region);
        }
        if (sources.empty() || reported.contains(requirement.argument))
        {
            continue;
        }
        reported.insert(requirement.argument);
        const std::string argument = firstLine(siteOf(requirement.argument));
        if (requirement.kind == "вложенный")
        {
            error(siteOf(requirement.argument), 416,
                say("через `", "through `") + argument
                    + say("` ветвь получает `&изм` в общую арену: две задачи писали бы в неё без синхронизации",
                        "` a branch gets `&изм` into a shared arena: two tasks would write into it without "
                        "synchronization"));
            continue;
        }
        std::vector<Note> notes;
        for (const BranchRequirement& other : analysis.branchRequirements)
        {
            if (other.argument == requirement.argument || other.call == requirement.call || other.kind != "верх")
            {
                continue;
            }
            bool shared = false;
            if (RegionTable* above = upper.find(other.region))
            {
                for (const auto& [region, cause] : above->entries())
                {
                    shared = shared || std::find(sources.begin(), sources.end(), region) != sources.end();
                }
            }
            if (shared)
            {
                notes.push_back(Note{siteOf(other.argument),
                    say("вторая ветвь получает ту же изменяемую ссылку",
                        "the second branch gets the same mutable reference"),
                    nullptr});
                reported.insert(other.argument);
                break;
            }
        }
        error(siteOf(requirement.argument), 408,
            "`" + argument
                + say("` — `&изм` в регион: задаче передают `&изм` только на собственные места функции, а в регионе "
                      "исключительность не проверяется",
                    "` is `&изм` into a region: a task gets `&изм` only to the function's own places, and exclusivity "
                    "is not checked in a region"),
            notes);
    }
}

void Solver::linearity()
{
    bool any = false;
    for (Binding* binding : analysis.bindings)
    {
        any = any || binding->linear || binding->type->kind == TypeKind::RegValue;
    }
    if (!any)
    {
        return;
    }
    const size_t count = points.size();
    std::vector<std::optional<State>> inputs(count);
    std::vector<std::optional<State>> outputs(count);
    std::map<uint64_t, std::set<size_t>> moves;
    std::set<uint64_t> reported;
    inputs[0] = State{};
    std::deque<size_t> queue{0};
    std::set<size_t> queued{0};
    while (!queue.empty())
    {
        const size_t number = queue.front();
        queue.pop_front();
        queued.erase(number);
        Point* at = points[number];
        State fresh = step(at, inputs[number].value_or(State{}), moves, reported, false);
        if (outputs[number] != fresh)
        {
            outputs[number] = fresh;
            for (Point* next : at->next)
            {
                State merged;
                for (Point* previous : next->previous)
                {
                    if (!outputs[previous->number])
                    {
                        continue;
                    }
                    for (const auto& [binding, flags] : *outputs[previous->number])
                    {
                        merged[binding] |= flags;
                    }
                }
                if (inputs[next->number] != merged)
                {
                    inputs[next->number] = merged;
                    if (!queued.contains(next->number))
                    {
                        queue.push_back(next->number);
                        queued.insert(next->number);
                    }
                }
            }
        }
    }
    for (Point* at : points)
    {
        if (!inputs[at->number])
        {
            continue;
        }
        checkMerge(at, outputs, reported, moves);
        step(at, *inputs[at->number], moves, reported, true);
    }
}

void Solver::checkMerge(Point* at, const std::vector<std::optional<State>>& outputs, std::set<uint64_t>& reported,
    std::map<uint64_t, std::set<size_t>>& moves)
{
    if (at->previous.size() < 2)
    {
        return;
    }
    std::vector<const State*> states;
    for (Point* previous : at->previous)
    {
        if (outputs[previous->number])
        {
            states.push_back(&*outputs[previous->number]);
        }
    }
    if (states.size() < 2)
    {
        return;
    }
    std::set<uint64_t> numbers;
    for (const State* state : states)
    {
        for (const auto& [binding, flags] : *state)
        {
            numbers.insert(binding);
        }
    }
    for (uint64_t number : numbers)
    {
        std::vector<uint8_t> sets;
        for (const State* state : states)
        {
            const auto found = state->find(number);
            sets.push_back(found == state->end() ? NONE : found->second);
        }
        bool someAlive = false;
        bool allAlive = true;
        bool someDead = false;
        for (uint8_t flags : sets)
        {
            const bool live = (flags & (ALIVE | DEFERRED)) != 0;
            someAlive = someAlive || live;
            allAlive = allAlive && live;
            someDead = someDead || (flags & (MOVED | DEFERRED_EMPTY)) != 0;
        }
        if (!(someAlive && someDead && !allAlive))
        {
            continue;
        }
        if (reported.contains(number))
        {
            continue;
        }
        reported.insert(number);
        Binding* binding = bindingOf(number);
        const Site received = nameSite(binding, analysis.source);
        if (at->kind == PointKind::Header)
        {
            const std::set<size_t>& moved = moves[number];
            const size_t last = moved.empty() ? 0 : *moved.rbegin();
            const Site site = last != 0 ? points[last]->site : at->site;
            error(site, 412,
                say("линейное значение `", "linear value `") + binding->name
                    + say("` получено до цикла и потребляется в его теле: второй проход потребил бы его снова",
                        "` is obtained before the loop and consumed in its body: a second iteration would consume it "
                        "again"),
                {Note{received, say("получено здесь", "obtained here"), nullptr}});
        }
        else if (std::all_of(sets.begin(), sets.end(),
                     [](uint8_t flags) { return (flags & ~(DEFERRED | DEFERRED_EMPTY)) == 0; }))
        {
            std::vector<size_t> explicitMoves;
            for (size_t moved : moves[number])
            {
                if (!points[moved]->data.fromDeferred)
                {
                    explicitMoves.push_back(moved);
                }
            }
            std::vector<Note> notes{Note{received, say("получено здесь", "obtained here"), nullptr}};
            if (!explicitMoves.empty())
            {
                notes.push_back(
                    Note{points[explicitMoves.front()]->site, say("перемещено здесь", "moved here"), nullptr});
            }
            error(at->site, 411,
                say("отложенное потребление `", "deferred consumption of `") + binding->name
                    + say("` неоднозначно: на одних путях значение перемещено, на других живо",
                        "` is ambiguous: on some paths the value is moved, on others it is alive"),
                notes);
        }
        else
        {
            error(at->site, 411,
                say("линейное значение `", "linear value `") + binding->name
                    + say("` потреблено не на всех путях", "` is not consumed on all paths"),
                {Note{received, say("получено здесь", "obtained here"), nullptr}});
        }
    }
}

Solver::State Solver::step(
    Point* at, State state, std::map<uint64_t, std::set<size_t>>& moves, std::set<uint64_t>& reported, bool checking)
{
    const PointData& data = at->data;
    if (at->kind == PointKind::Define)
    {
        Binding* binding = data.binding;
        if (binding->linear || binding->type->kind == TypeKind::RegValue)
        {
            const auto found = state.find(binding->number);
            const uint8_t previous = found == state.end() ? NONE : found->second;
            state[binding->number] = (previous & (DEFERRED | DEFERRED_EMPTY)) != 0 ? DEFERRED : ALIVE;
        }
    }
    else if (at->kind == PointKind::Declare)
    {
        if (data.binding->linear)
        {
            state[data.binding->number] = NONE;
        }
    }
    else if (at->kind == PointKind::Overwrite)
    {
        Binding* root = data.place->root;
        const auto found = state.find(root->number);
        if (checking && found != state.end() && (found->second & ALIVE) != 0 && !reported.contains(root->number))
        {
            reported.insert(root->number);
            error(at->site, 411,
                say("запись в `", "write to `") + root->name
                    + say("` потеряла бы живое линейное значение: прежнее забирают `память.заменить`",
                        "` would lose a live linear value: take the old one with `память.заменить`"));
        }
    }
    else if (isAccess(at->kind))
    {
        const PlacePtr& target = data.place;
        Binding* root = target ? target->root : nullptr;
        const auto found = root != nullptr ? state.find(root->number) : state.end();
        if (root != nullptr && found != state.end())
        {
            const uint8_t previous = found->second;
            if (data.fromDeferred && (previous & DEFERRED_EMPTY) != 0 && target->path.empty())
            {
                if (checking && previous != DEFERRED_EMPTY && !reported.contains(root->number))
                {
                    reported.insert(root->number);
                    std::vector<Note> notes;
                    const std::set<size_t>& from = moves[root->number];
                    if (!from.empty())
                    {
                        notes.push_back(
                            Note{points[*from.begin()]->site, say("перемещено здесь", "moved here"), nullptr});
                    }
                    error(at->site, 411,
                        say("отложенное потребление `", "deferred consumption of `") + root->name
                            + say("` неоднозначно: на одних путях к выходу значение уже перемещено, на других живо",
                                "` is ambiguous: on some paths to the exit the value is already moved, on others it is "
                                "alive"),
                        notes);
                }
                return state;
            }
            const bool tracked = root->linear || root->type->kind == TypeKind::RegValue;
            if (checking && (previous & (MOVED | DEFERRED_EMPTY)) != 0 && !reported.contains(root->number) && tracked)
            {
                reported.insert(root->number);
                std::vector<size_t> from;
                for (size_t moved : moves[root->number])
                {
                    if (moved != at->number)
                    {
                        from.push_back(moved);
                    }
                }
                std::vector<Note> notes;
                std::string where;
                if (!from.empty())
                {
                    Point* moved = points[from.front()];
                    std::string explanation = say("перемещено здесь", "moved here");
                    if (moved->data.spawn)
                    {
                        explanation +=
                            say(": `запуск` перемещает аргументы в задачу", ": `запуск` moves arguments into the task");
                        where = say(" в задачу", " into a task");
                    }
                    notes.push_back(Note{moved->site, explanation, nullptr});
                }
                error(at->site, 410,
                    say("значение `", "value `") + root->name + say("` уже перемещено", "` has already been moved")
                        + where,
                    notes);
            }
            if (at->kind == PointKind::Move && target->path.empty())
            {
                moves[root->number].insert(at->number);
                if ((previous & ~(DEFERRED | DEFERRED_EMPTY)) == 0 && (previous & DEFERRED) != 0)
                {
                    state[root->number] = DEFERRED_EMPTY;
                }
                else
                {
                    state[root->number] = MOVED;
                }
            }
            else if (at->kind == PointKind::Move)
            {
                moves[root->number].insert(at->number);
                state[root->number] = MOVED;
            }
        }
    }
    else if (at->kind == PointKind::Defer)
    {
        for (Binding* binding : data.bindings)
        {
            const auto found = state.find(binding->number);
            if (found != state.end() && (found->second & ALIVE) != 0)
            {
                state[binding->number] = DEFERRED;
            }
        }
    }
    else if (at->kind == PointKind::ScopeEnd)
    {
        for (Binding* binding : data.bindings)
        {
            const auto found = state.find(binding->number);
            if (found == state.end())
            {
                continue;
            }
            if (checking && (found->second & ALIVE) != 0 && !reported.contains(binding->number))
            {
                reported.insert(binding->number);
                reportUnconsumed(at, binding);
            }
            state.erase(binding->number);
        }
    }
    return state;
}

void Solver::reportUnconsumed(Point* at, Binding* binding)
{
    const std::string& exit = at->data.exit;
    std::string message;
    if (exit == "попытка")
    {
        message = say("линейное значение `", "linear value `") + binding->name
            + say("` не потреблено, если `попытка` выходит из функции досрочно",
                "` is not consumed if `попытка` leaves the function early");
    }
    else if (exit == "возврат")
    {
        message = say("линейное значение `", "linear value `") + binding->name
            + say("` не потреблено до `возврат`", "` is not consumed before `возврат`");
    }
    else if (exit == "прервать" || exit == "продолжить")
    {
        message = say("линейное значение `", "linear value `") + binding->name
            + say("` не потреблено до `", "` is not consumed before `") + exit + "`";
    }
    else
    {
        message = say("линейное значение `", "linear value `") + binding->name
            + say("` не потреблено до конца блока", "` is not consumed before the end of the block");
    }
    std::string explanation = say("получено здесь", "obtained here");
    if (const std::optional<std::string> method = consumer(binding->type))
    {
        explanation += say("; `отложить ", "; `отложить ") + binding->name + "." + *method
            + say("()` сразу после получения потребит его на всех выходах",
                "()` right after obtaining it consumes it on every exit");
    }
    error(at->site, 411, message, {Note{nameSite(binding, analysis.source), explanation, nullptr}});
}

std::optional<std::string> Solver::consumer(const TypePtr& type)
{
    Ordered<FunctionDecl*>* methods = analysis.program.methodsOf(type);
    if (methods == nullptr)
    {
        return std::nullopt;
    }
    for (auto& [key, method] : *methods)
    {
        try
        {
            analysis.program.header(*method);
        }
        catch (const ProgramError&)
        {
            continue;
        }
        if (method->parameters.size() == 1 && method->parameters.front().form == "сам" && method->result
            && method->result->simple("пусто"))
        {
            return method->name;
        }
    }
    return std::nullopt;
}

std::vector<Report> reportsFor(const Findings& findings, Unit* unit)
{
    struct Entry
    {
        std::pair<uint32_t, uint32_t> position;
        Report report;
    };
    std::vector<Entry> entries;
    std::set<std::tuple<uint32_t, uint32_t, uint16_t>> seen;
    const auto lengthOf = [](const Site& site)
    {
        if (site.node != nullptr)
        {
            return site.node->last - site.node->first;
        }
        return site.token ? site.token->end - site.token->offset : 0U;
    };
    for (const Finding& finding : findings.items)
    {
        if (finding.unit != unit)
        {
            continue;
        }
        std::string anchor = finding.anchor;
        if (anchor.empty() && finding.site.node != nullptr && finding.site.node->kind == Kind::Prefix
            && finding.site.node->op == "попытка")
        {
            anchor = "попытка";
        }
        const uint32_t offset = finding.site.offset();
        const std::pair<uint32_t, uint32_t> position = unit->tree->position(offset);
        if (!seen.insert({position.first, position.second, finding.code}).second)
        {
            continue;
        }
        Report report{finding.code, offset, lengthOf(finding.site), finding.message, {}, std::nullopt};
        if (!anchor.empty())
        {
            report.anchor = anchor;
        }
        for (const Note& note : finding.notes)
        {
            if ((note.unit != nullptr && note.unit != unit) || !note.site)
            {
                continue;
            }
            report.notes.push_back(ReportNote{note.site.offset(), lengthOf(note.site), note.text});
        }
        entries.push_back(Entry{position, std::move(report)});
    }
    std::stable_sort(entries.begin(), entries.end(),
        [](const Entry& left, const Entry& right) { return left.position < right.position; });
    std::vector<Report> reports;
    for (Entry& entry : entries)
    {
        reports.push_back(std::move(entry.report));
    }
    return reports;
}

}
