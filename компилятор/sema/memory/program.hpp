#pragma once

#include "sema/memory/ast.hpp"
#include "sema/memory/types.hpp"
#include "syntax/diagnostic.hpp"

#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace splav
{
class Program;
struct Module;
}

namespace splav::memory
{

template <typename Value>
class Ordered
{
public:
    Value* find(const std::string& key)
    {
        const auto found = index.find(key);
        return found == index.end() ? nullptr : &entries[found->second].second;
    }

    const Value* find(const std::string& key) const
    {
        const auto found = index.find(key);
        return found == index.end() ? nullptr : &entries[found->second].second;
    }

    bool contains(const std::string& key) const
    {
        return index.contains(key);
    }

    Value& set(const std::string& key, Value value)
    {
        if (Value* existing = find(key))
        {
            *existing = std::move(value);
            return *existing;
        }
        index[key] = entries.size();
        entries.emplace_back(key, std::move(value));
        return entries.back().second;
    }

    Value& at(const std::string& key)
    {
        if (Value* existing = find(key))
        {
            return *existing;
        }
        return set(key, Value{});
    }

    size_t size() const
    {
        return entries.size();
    }

    bool empty() const
    {
        return entries.empty();
    }

    auto begin()
    {
        return entries.begin();
    }

    auto end()
    {
        return entries.end();
    }

    auto begin() const
    {
        return entries.begin();
    }

    auto end() const
    {
        return entries.end();
    }

private:
    std::vector<std::pair<std::string, Value>> entries;
    std::unordered_map<std::string, size_t> index;
};

struct ProgramError
{
    std::string message;
};

struct Parameter
{
    std::string name;
    std::string form;
    TypePtr type;
    bool comptime = false;
    bool mutableAccess = false;
    const Node* node = nullptr;
};

struct Contract
{
    Region* large = nullptr;
    Region* small = nullptr;
    Site reason;
    Unit* reasonUnit = nullptr;
};

struct TypeDecl
{
    std::string name;
    std::string kind;
    Unit* unit = nullptr;
    const Node* node = nullptr;
    std::vector<std::string> typeParameters;
    std::vector<Region*> regionParameters;
    Ordered<Region*> labels;
    Ordered<TypePtr> fields;
    std::set<std::string> openFields;
    Ordered<VariantFields> variants;
    bool linearExplicit = false;
    bool pinnedExplicit = false;
    bool frame = false;
    bool capsule = false;
    std::set<std::string> labelNames;
    bool builtin = false;
    Ordered<FunctionDecl*> methods;
    std::set<size_t> invariantRegions;
    std::set<size_t> invariantTypes;
    std::optional<std::string> regionField;
    bool syntheticNode = false;

    bool invariantRegion(size_t index) const;
    bool invariantType(size_t index) const;
};

struct FunctionDecl
{
    std::string name;
    Unit* unit = nullptr;
    const Node* node = nullptr;
    const Node* signature = nullptr;
    const TypeDecl* owner = nullptr;
    std::optional<std::string> builtinOwner;
    std::vector<std::string> ownerParameters;
    std::vector<Parameter> parameters;
    std::vector<std::string> comptime;
    bool requiresRegion = false;
    TypePtr result;
    const Node* body = nullptr;
    std::set<std::string> attributes;
    bool builtin = false;
    std::vector<Region*> signatureRegions;
    Region* context = nullptr;
    std::vector<Contract> contract;
    bool headerReady = false;
    bool closure = false;
    std::unique_ptr<Node> syntheticBody;
    std::vector<std::unique_ptr<Node>> syntheticNodes;

    bool method() const;
    std::string fullName() const;
};

struct Constant
{
    std::string name;
    Unit* unit = nullptr;
    const Node* node = nullptr;
    TypePtr type;
    TypePtr alias;
    bool aliasResolved = false;
    bool inProgress = false;
};

struct Unit
{
    std::string name;
    std::string source;
    std::shared_ptr<const GreenNode> green;
    std::unique_ptr<Tree> tree;
    splav::Module* sema = nullptr;
    Ordered<Unit*> imports;
    Ordered<TypeDecl*> types;
    Ordered<FunctionDecl*> functions;
    Ordered<Ordered<FunctionDecl*>> methods;
    Ordered<Constant*> constants;
    Ordered<const Node*> traits;
    std::vector<FunctionDecl*> functionList;
};

struct TypeScope
{
    Unit* unit = nullptr;
    TypeMap parameters;
    TypePtr self;
};

using RegionFor = std::function<Region*(const std::string& role, const std::optional<std::string>& label, Site site)>;

struct DeclarationError
{
    Unit* unit = nullptr;
    Site site;
    uint16_t code = 0;
    std::string message;
    std::vector<std::pair<Site, std::string>> notes;
    std::string anchor;
};

class Program
{
public:
    Program(splav::Program& sema, std::optional<std::filesystem::path> snapshots);

    Unit* load(const std::string& name);
    Unit* loadModule(splav::Module& module);
    void prepare();

    TypePtr resolveType(const Node* node, const TypeScope& scope, const RegionFor& regionFor, bool field = false,
        const std::string& role = "внешний");
    TypePtr instance(const TypeDecl* decl, const std::vector<const Node*>& arguments, const TypeScope& scope,
        const RegionFor& regionFor, bool field, const TypeScope* argumentScope = nullptr);
    TypePtr freshenAlias(const TypePtr& type, const RegionFor& regionFor, Site site);
    TypePtr constantAsType(Constant& constant);
    bool looksLikeType(const Node* node, Unit* unit);
    TypeDecl* typeByName(Unit* unit, const std::string& name);
    TypeDecl* typeByPath(Unit* unit, const Node* node);
    void header(FunctionDecl& function);
    std::vector<Contract> defaultContract(const FunctionDecl& function);
    Ordered<FunctionDecl*>* methodsOf(const TypePtr& type);
    Unit* unitNamed(const std::string& name);
    Node& synthesize();
    FunctionDecl& cloneFunction(const FunctionDecl& original);
    std::string say(std::string_view russian, std::string_view english) const;
    bool english() const;

    Language language = Language::Russian;
    std::function<std::optional<bool>(Unit&, const SyntaxNodeView&, const TypeMap&)> decide;

    RegionPool regions;
    std::vector<Unit*> order;
    Unit* prelude = nullptr;
    std::vector<DeclarationError> declarationErrors;

private:
    Unit* loadSource(const std::string& name, const std::string& source, splav::Module* sema);
    void collectDeclarations(Unit& unit);
    bool typeFromFunction(Unit& unit, const Node* item);
    void pin(Unit& unit, const Node* item);
    std::optional<std::string> regionFieldOf(const TypeDecl& decl);
    std::vector<const Node*> fieldTypeNodes(const TypeDecl& decl);
    void collectLabels(const Node* node, std::set<std::string>& labels);
    bool fieldsHaveRegions(const TypeDecl& decl, const std::unordered_map<const TypeDecl*, bool>& has);
    bool nodeHasRegions(const Node* node, Unit* unit, const std::unordered_map<const TypeDecl*, bool>& has,
        const std::set<std::string>& parameters);
    void resolveFields(TypeDecl& decl);
    void checkFrameField(const TypeDecl& decl, const Node* field, const TypePtr& type);
    void computeVariance(const std::vector<TypeDecl*>& decls);
    void varianceWalk(const TypePtr& type, bool invariant, std::vector<std::pair<const Type*, bool>>& parameters,
        std::vector<std::pair<Region*, bool>>& regions);
    TypePtr typeByNameNode(const Node* node, const TypeScope& scope, const std::vector<const Node*>& arguments,
        const RegionFor& regionFor, bool field);
    TypePtr typeByMember(const Node* node, const TypeScope& scope, const std::vector<const Node*>& arguments,
        const RegionFor& regionFor, bool field);

    splav::Program& sema;
    std::optional<std::filesystem::path> snapshotRoot;
    Ordered<Unit*> units;
    std::deque<Unit> unitStore;
    std::deque<TypeDecl> typeStore;
    std::deque<FunctionDecl> functionStore;
    std::deque<Constant> constantStore;
    std::deque<Node> syntheticNodes;
};

bool isSimpleName(const std::string& name);

}
