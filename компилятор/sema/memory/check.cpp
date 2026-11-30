#include "sema/memory/check.hpp"

#include "sema/declarations.hpp"
#include "sema/memory/solver.hpp"
#include "sema/naming.hpp"
#include "sema/program.hpp"
#include "sema/types.hpp"

#include <map>
#include <memory>
#include <set>

namespace splav::memory
{

namespace
{

constexpr int ROUNDS = 8;

std::set<std::pair<const Region*, const Region*>> keysOf(const std::vector<Contract>& contract)
{
    std::set<std::pair<const Region*, const Region*>> keys;
    for (const Contract& entry : contract)
    {
        keys.emplace(entry.large, entry.small);
    }
    return keys;
}

splav::TypePtr semanticType(const TypePtr& type, Declarations& declarations)
{
    if (!type)
    {
        return nullptr;
    }
    switch (type->kind)
    {
    case TypeKind::Simple:
    {
        splav::TypePtr simple = splav::builtinType(type->name);
        return simple->kind == splav::TypeKind::Unknown ? nullptr : simple;
    }
    case TypeKind::Slice:
        return type->string ? splav::builtinType("стр") : nullptr;
    case TypeKind::Composite:
    {
        if (type->decl == nullptr || type->decl->unit == nullptr || type->decl->unit->sema == nullptr)
        {
            return nullptr;
        }
        const Entry* entry = declarations.lookup(type->decl->unit->sema, nameKey(type->decl->name));
        if (entry == nullptr || entry->kind != EntryKind::Type)
        {
            return nullptr;
        }
        std::vector<splav::TypePtr> arguments;
        for (const TypePtr& item : type->items)
        {
            splav::TypePtr converted = semanticType(item, declarations);
            if (!converted)
            {
                return nullptr;
            }
            arguments.push_back(std::move(converted));
        }
        return splav::namedType(entry->type, std::move(arguments));
    }
    default:
        return nullptr;
    }
}

}

std::vector<Report> checkMemory(splav::Program& sema, splav::Module& module,
    const std::optional<std::filesystem::path>& snapshots, Language language, const EvaluatorFactory& evaluators)
{
    try
    {
        Program program(sema, snapshots);
        program.language = language;
        struct Deciding
        {
            std::unique_ptr<Declarations> declarations;
            std::unique_ptr<ComptimeEvaluator> evaluator;
        };
        std::map<Unit*, Deciding> deciding;
        if (evaluators)
        {
            program.decide = [&](Unit& unit, const SyntaxNodeView& condition,
                                 const TypeMap& types) -> std::optional<bool>
            {
                if (unit.sema == nullptr)
                {
                    return std::nullopt;
                }
                Deciding& entry = deciding[&unit];
                if (!entry.evaluator)
                {
                    entry.declarations = std::make_unique<Declarations>(sema, *unit.sema);
                    entry.evaluator = evaluators(sema, *unit.sema, *entry.declarations);
                }
                if (!entry.evaluator)
                {
                    return std::nullopt;
                }
                std::vector<std::pair<std::string, splav::TypePtr>> bindings;
                for (const auto& [name, type] : types)
                {
                    splav::TypePtr converted = semanticType(type, *entry.declarations);
                    if (!converted)
                    {
                        return std::nullopt;
                    }
                    bindings.emplace_back(name, std::move(converted));
                }
                return entry.evaluator->evaluateCondition(condition, *unit.sema, bindings);
            };
        }
        Unit* entry = program.loadModule(module);
        program.prepare();
        std::vector<FunctionDecl*> functions;
        for (Unit* unit : program.order)
        {
            for (FunctionDecl* function : unit->functionList)
            {
                if (function->body != nullptr)
                {
                    functions.push_back(function);
                }
            }
        }
        Findings findings;
        for (int round = 0; round < ROUNDS; ++round)
        {
            findings = Findings{};
            findings.instances = std::make_shared<InstanceState>();
            findings.suspension = std::make_shared<SuspensionGraph>();
            for (const DeclarationError& failure : program.declarationErrors)
            {
                std::vector<Note> notes;
                for (const auto& [site, text] : failure.notes)
                {
                    notes.push_back(Note{site, text, nullptr});
                }
                findings.items.push_back(
                    Finding{failure.unit, failure.site, failure.code, failure.message, notes, failure.anchor});
            }
            bool changed = false;
            for (FunctionDecl* function : functions)
            {
                try
                {
                    program.header(*function);
                    function->closure = false;
                    Analysis analysis(program, *function, findings);
                    analysis.run();
                    const std::vector<Contract> contract = Solver(analysis, findings).run();
                    for (Analysis* nested : findings.nested)
                    {
                        Solver(*nested, findings).run();
                    }
                    findings.nested.clear();
                    if (keysOf(contract) != keysOf(function->contract))
                    {
                        function->contract = contract;
                        changed = true;
                    }
                }
                catch (const ProgramError&)
                {
                    findings.nested.clear();
                }
                catch (const Unsupported&)
                {
                    findings.nested.clear();
                }
            }
            if (!changed)
            {
                break;
            }
        }
        findings.suspension->check(program, findings);
        return reportsFor(findings, entry);
    }
    catch (const ProgramError&)
    {
        return {};
    }
}

}
