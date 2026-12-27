#pragma once

#include "syntax/green.hpp"
#include "syntax/parser.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace splav
{

enum class ModuleKind
{
    Source,
    CHeader,
};

struct Type;

struct Module
{
    std::string name;
    ModuleKind kind = ModuleKind::Source;
    std::filesystem::path path;
    std::string source;
    std::shared_ptr<const GreenNode> root;
    std::vector<Diagnostic> syntax;
    bool library = false;
    bool resumed = false;
    std::map<std::pair<uint32_t, const GreenNode*>, std::shared_ptr<const Type>> assigned;

    bool readable() const
    {
        return root != nullptr && (syntax.empty() || resumed);
    }
};

class Program
{
public:
    Program(std::filesystem::path packageRoot, std::optional<std::filesystem::path> libraryRoot);

    void overlay(const std::filesystem::path& file, std::string contents);
    void recoverFrom(const std::filesystem::path& file);
    Module* loadEntry(const std::filesystem::path& file);
    Module* loadSource(const std::string& source, const std::string& name);
    Module* find(const std::string& name);
    Module* header(const std::string& file);
    std::optional<std::filesystem::path> locate(const std::string& name) const;
    Module* prelude();

    const std::vector<std::unique_ptr<Module>>& modules() const;
    std::vector<const Module*> brokenDependencies(const Module& entry) const;

private:
    Module* store(std::unique_ptr<Module> module);
    Module* read(const std::string& name, const std::filesystem::path& path, bool library);

    std::filesystem::path packageRoot;
    std::optional<std::filesystem::path> libraryRoot;
    std::vector<std::unique_ptr<Module>> loaded;
    std::map<std::string, Module*> byName;
    std::map<std::string, Module*> headers;
    std::map<std::filesystem::path, std::string> overlays;
    std::set<std::filesystem::path> recovering;
};

std::filesystem::path findPackageRoot(const std::filesystem::path& file);
std::optional<std::filesystem::path> findLibraryRoot(const std::filesystem::path& start);
std::string moduleNameFor(const std::filesystem::path& packageRoot, const std::filesystem::path& file);
std::string modulePathText(const std::string& name);

}
