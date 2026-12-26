#pragma once

#include "sema/checker.hpp"
#include "sema/program.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace splav::lsp
{

struct Note
{
    uint32_t offset = 0;
    uint32_t length = 0;
    std::string text;
};

struct Problem
{
    uint32_t offset = 0;
    uint32_t length = 0;
    std::string code;
    std::string message;
    std::vector<Note> notes;
};

struct Span
{
    uint32_t offset = 0;
    uint32_t length = 0;
    std::string text;
};

struct Target
{
    std::filesystem::path file;
    std::string source;
    uint32_t offset = 0;
    uint32_t length = 0;
};

struct Symbol
{
    std::string name;
    int kind = 0;
    uint32_t offset = 0;
    uint32_t end = 0;
    uint32_t nameOffset = 0;
    uint32_t nameLength = 0;
};

class Analysis
{
public:
    Analysis(const std::filesystem::path& file, const std::map<std::filesystem::path, std::string>& open,
        const std::optional<std::filesystem::path>& library);

    const std::vector<Problem>& problems() const;
    const std::string& source() const;
    std::optional<Span> hover(uint32_t offset);
    std::optional<Target> definition(uint32_t offset);
    std::vector<Symbol> symbols() const;
    std::optional<std::string> formatted() const;

private:
    struct Scope
    {
        const FunctionInfo* function = nullptr;
        Facts facts;
    };

    void check(const std::optional<std::filesystem::path>& library);
    void reportSyntax();
    bool reportBrokenDependencies();
    Scope* scopeAt(uint32_t offset);
    std::optional<Span> labelHover(const Scope& scope, uint32_t offset) const;
    std::vector<SyntaxNodeView> pathTo(uint32_t offset) const;
    std::optional<SyntaxToken> identifierAt(uint32_t offset) const;
    std::optional<Target> declarationOf(const NameFact& fact) const;
    std::optional<Target> functionTarget(const FunctionInfo& function) const;
    std::optional<Target> typeTarget(const TypeDecl& type) const;
    std::optional<Target> fieldTarget(const TypePtr& object, const std::string& key) const;

    std::filesystem::path path;
    std::string original;
    std::shared_ptr<Program> program;
    Module* module = nullptr;
    std::unique_ptr<Typer> typer;
    std::vector<Problem> found;
    std::map<const FunctionInfo*, Scope> scopes;
};

}
