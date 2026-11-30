#include "sema/memory/suspension.hpp"

#include "sema/memory/body.hpp"

namespace splav::memory
{

namespace
{

constexpr std::string_view PRIMITIVE = "Приостанавливается";
constexpr std::string_view FORBIDDEN = "БезПриостановки";

std::string shortModule(const std::string& name)
{
    const size_t dot = name.rfind('.');
    return dot == std::string::npos ? name : name.substr(dot + 1);
}

std::string nameIn(const FunctionDecl& function, const Unit* unit)
{
    if (function.unit == unit)
    {
        return "`" + function.fullName() + "`";
    }
    return "`" + shortModule(function.unit->name) + "." + function.fullName() + "`";
}

}

void SuspensionGraph::record(const FunctionDecl& function, SuspensionEntry entry)
{
    const Node* key = function.node;
    if (!vertices.contains(key))
    {
        vertices[key] =
            SuspensionVertex{function.unit, function.fullName(), function.attributes.contains(std::string(FORBIDDEN))};
        order.push_back(key);
    }
    const void* target = entry.kind == SuspensionEntry::Kind::Call ? static_cast<const void*>(entry.callee) : nullptr;
    if (!seen.insert({key, static_cast<int>(entry.kind), target, entry.node}).second)
    {
        return;
    }
    entries[key].push_back(std::move(entry));
}

std::optional<SuspensionGraph::Path> SuspensionGraph::pathOf(
    const SuspensionEntry& entry, Unit* unit, const std::map<const Node*, Path>& known) const
{
    if (entry.kind == SuspensionEntry::Kind::Source)
    {
        return Path{SuspensionStep{entry.node, entry.kind, nullptr, entry.description, unit, false}};
    }
    if (entry.kind != SuspensionEntry::Kind::Call)
    {
        return std::nullopt;
    }
    if (entry.callee->attributes.contains(std::string(PRIMITIVE)))
    {
        return Path{SuspensionStep{entry.node, entry.kind, entry.callee, {}, unit, true}};
    }
    const auto further = known.find(entry.callee->node);
    if (further == known.end())
    {
        return std::nullopt;
    }
    Path path{SuspensionStep{entry.node, entry.kind, entry.callee, {}, unit, false}};
    path.insert(path.end(), further->second.begin(), further->second.end());
    return path;
}

std::map<const Node*, SuspensionGraph::Path> SuspensionGraph::paths() const
{
    std::map<const Node*, Path> known;
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (const Node* key : order)
        {
            if (known.contains(key))
            {
                continue;
            }
            const auto found = entries.find(key);
            if (found == entries.end())
            {
                continue;
            }
            Unit* unit = vertices.at(key).unit;
            for (const SuspensionEntry& entry : found->second)
            {
                if (std::optional<Path> path = pathOf(entry, unit, known))
                {
                    known[key] = std::move(*path);
                    changed = true;
                    break;
                }
            }
        }
    }
    return known;
}

void SuspensionGraph::check(const Program& program, Findings& findings) const
{
    const std::map<const Node*, Path> known = paths();
    const auto link = [&program](const SuspensionStep& step, const Unit* unit)
    {
        if (step.kind == SuspensionEntry::Kind::Source)
        {
            return step.description;
        }
        if (step.primitive)
        {
            return nameIn(*step.callee, unit) + program.say(" приостанавливается", " suspends");
        }
        return nameIn(*step.callee, unit);
    };
    const auto describe = [&link](const std::string& start, const Path& path, const Unit* unit)
    {
        std::string text = start;
        for (const SuspensionStep& step : path)
        {
            text += " → " + link(step, unit);
        }
        return text;
    };
    const auto notesOf = [&program, &link](const Path& path, const Unit* unit, bool fromFirst)
    {
        std::vector<Note> notes;
        for (size_t index = fromFirst ? 0 : 1; index < path.size(); ++index)
        {
            const SuspensionStep& step = path[index];
            const std::string what = step.kind == SuspensionEntry::Kind::Source || step.primitive
                ? link(step, unit)
                : program.say("вызов ", "call to ") + link(step, unit);
            notes.push_back(Note{siteOf(step.node), program.say("здесь ", "here ") + what, step.unit});
        }
        return notes;
    };
    for (const Node* key : order)
    {
        const SuspensionVertex& function = vertices.at(key);
        if (!function.forbidden)
        {
            continue;
        }
        Unit* unit = function.unit;
        if (const auto found = known.find(key); found != known.end())
        {
            const Path& path = found->second;
            findings.items.push_back(Finding{unit, siteOf(path.front().node), 421,
                "`" + function.name
                    + program.say("` объявлена `[БезПриостановки]`, но может приостановиться: ",
                        "` is declared `[БезПриостановки]` but may suspend: ")
                    + describe("`" + function.name + "`", path, unit),
                notesOf(path, unit, false), {}});
        }
        if (const auto own = entries.find(key); own != entries.end())
        {
            for (const SuspensionEntry& entry : own->second)
            {
                if (entry.kind == SuspensionEntry::Kind::Value && !entry.parameter)
                {
                    const std::string through = entry.dynamic
                        ? program.say("`дин`", "`дин`")
                        : program.say("функциональное значение", "a function value");
                    findings.items.push_back(Finding{unit, siteOf(entry.node), 421,
                        "`" + function.name
                            + program.say("` объявлена `[БезПриостановки]`, а вызов через ",
                                "` is declared `[БезПриостановки]`, and a call through ")
                            + through
                            + program.say(" не проверить на приостановку: вызывают функцию по имени или функциональный "
                                          "параметр",
                                " cannot be checked for suspension: call a function by name or a function parameter"),
                        {}, {}});
                }
            }
        }
    }
    for (const Node* key : order)
    {
        const auto own = entries.find(key);
        if (own == entries.end())
        {
            continue;
        }
        Unit* unit = vertices.at(key).unit;
        for (const SuspensionEntry& entry : own->second)
        {
            if (entry.kind != SuspensionEntry::Kind::Call || !entry.callee->attributes.contains(std::string(FORBIDDEN)))
            {
                continue;
            }
            for (const auto& [parameter, literal] : entry.closures)
            {
                const auto found = known.find(literal);
                if (found == known.end())
                {
                    continue;
                }
                findings.items.push_back(Finding{unit, siteOf(literal), 421,
                    program.say("замыкание для параметра `", "closure for parameter `") + parameter
                        + program.say("` функции ", "` of function ") + nameIn(*entry.callee, unit)
                        + program.say(
                            " с `[БезПриостановки]` может приостановиться: ", " with `[БезПриостановки]` may suspend: ")
                        + describe(program.say("замыкание", "closure"), found->second, unit),
                    notesOf(found->second, unit, true), {}});
            }
        }
    }
}

}
