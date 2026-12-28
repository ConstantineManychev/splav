#pragma once

#include "sema/comptime.hpp"
#include "sema/facts.hpp"
#include "sema/program.hpp"
#include "sema/report.hpp"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace splav
{

std::vector<Report> checkTypes(
    Program& program, Module& module, Language language, const EvaluatorFactory& evaluators = {});

class Typer
{
public:
    Typer(Program& program, Module& entry, const EvaluatorFactory& evaluators);
    ~Typer();

    const Declarations& declarations() const;
    Facts function(const FunctionInfo& function, const std::map<std::string, TypePtr>& bindings);
    Facts constant(Module& module, const SyntaxNodeView& item);
    std::vector<TypePtr> fields(const TypePtr& named);
    std::vector<std::vector<TypePtr>> variants(const TypePtr& named);
    bool implements(const TypePtr& named, const TypeDecl* trait);

private:
    struct State;
    std::unique_ptr<State> state;
};

}
