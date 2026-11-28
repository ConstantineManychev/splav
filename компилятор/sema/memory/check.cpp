#include "sema/memory/check.hpp"

#include "sema/memory/solver.hpp"
#include "sema/program.hpp"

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

}

std::vector<Report> checkMemory(splav::Program& sema, const splav::Module& module,
    const std::optional<std::filesystem::path>& snapshots, Language language)
{
    try
    {
        Program program(sema, snapshots);
        program.language = language;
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
        return reportsFor(findings, entry);
    }
    catch (const ProgramError&)
    {
        return {};
    }
}

}
