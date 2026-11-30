#pragma once

#include "sema/memory/ast.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace splav::memory
{

struct Place;
struct TypeDecl;
struct FunctionDecl;
struct Unit;

struct Site
{
    const Node* node = nullptr;
    std::optional<Token> token;

    explicit operator bool() const;
    uint32_t offset() const;
};

Site siteOf(const Node* node);
Site siteOf(const Token& token);

enum class RegionKind : uint8_t
{
    Variable,
    Static,
    Task,
    Parameter,
    Capsule,
    Signature,
    Block,
    Value,
    Borrow,
    Object,
};

struct Region
{
    RegionKind kind = RegionKind::Variable;
    std::string name;
    Site site;
    uint64_t number = 0;
    std::string role;
    std::optional<std::string> parameter;
    std::optional<std::string> label;
    bool hasEnds = false;
    std::vector<size_t> ends;
    Region* source = nullptr;
    Region* support = nullptr;
    std::vector<Region*> outer;
    size_t depth = 0;
    std::shared_ptr<Place> place;
    bool mutableBorrow = false;
    std::optional<size_t> point;

    bool concrete() const;
};

class RegionPool
{
public:
    RegionPool();

    Region* make(RegionKind kind, std::string name, Site site = {});
    Region* variable(std::string origin, Site site = {});
    Region* staticRegion();
    Region* taskRegion();
    Region* objectRegion();

private:
    std::deque<Region> regions;
    uint64_t next = 1;
    Region* staticOne = nullptr;
    Region* taskOne = nullptr;
    Region* objectOne = nullptr;
};

enum class TypeKind : uint8_t
{
    Simple,
    Unknown,
    TypeParameter,
    Reference,
    Slice,
    Array,
    Optional,
    Tuple,
    Composite,
    Arena,
    RegValue,
    Function,
    TypeValue,
    ModuleValue,
    Callable,
};

struct Type;
using TypePtr = std::shared_ptr<const Type>;

struct Type
{
    TypeKind kind = TypeKind::Unknown;
    std::string name;
    bool mutableAccess = false;
    bool string = false;
    Region* region = nullptr;
    TypePtr target;
    const Node* length = nullptr;
    std::vector<TypePtr> items;
    const TypeDecl* decl = nullptr;
    std::vector<Region*> regions;
    Unit* unit = nullptr;
    std::vector<FunctionDecl*> functions;
    TypePtr owner;

    bool is(TypeKind wanted) const;
    bool simple(std::string_view wanted) const;
};

using RegionMap = std::unordered_map<const Region*, Region*>;
using TypeMap = std::map<std::string, TypePtr>;
using Variance = std::vector<std::pair<Region*, bool>>;
using VariantFields = std::vector<std::pair<std::optional<std::string>, TypePtr>>;

TypePtr simpleType(std::string name);
TypePtr unknownType(std::string reason);
TypePtr typeParameter(std::string name);
TypePtr referenceType(bool mutableAccess, Region* region, TypePtr target);
TypePtr sliceType(bool mutableAccess, Region* region, TypePtr element, bool string = false);
TypePtr stringType(Region* region);
TypePtr arrayType(TypePtr element, const Node* length);
TypePtr optionalType(TypePtr inner);
TypePtr tupleType(std::vector<TypePtr> items);
TypePtr compositeType(const TypeDecl* decl, std::vector<TypePtr> types, std::vector<Region*> regions);
TypePtr arenaType(Region* region);
TypePtr regValueType(Region* region);
TypePtr functionType(std::string kind, std::vector<TypePtr> parameters, TypePtr result, std::vector<Region*> captured);
TypePtr typeValue(TypePtr type);
TypePtr moduleValue(Unit* unit);
TypePtr callableType(std::vector<FunctionDecl*> functions, TypePtr owner);

TypePtr voidType();
TypePtr neverType();
TypePtr boolType();
TypePtr sizeType();
TypePtr metaType();
TypePtr byteType();
TypePtr charType();

void collect(const TypePtr& type, Variance& into, bool invariant);
Variance collectWithVariance(const TypePtr& type);
std::vector<Region*> regionsOf(const TypePtr& type);
TypePtr substitute(const TypePtr& type, const RegionMap& regions, const TypeMap* types = nullptr);

TypeMap typeSubstitution(const TypePtr& composite);
RegionMap regionSubstitution(const TypePtr& composite);
TypePtr fieldOf(const TypePtr& composite, const std::string& name);
std::optional<VariantFields> variantOf(const TypePtr& composite, const std::string& name);

bool capsule(const TypeDecl* decl);
Region* capsuleRegion(const TypePtr& type);
std::vector<Region*> capsuleRegions(const TypePtr& type, int depth = 0);
std::vector<TypePtr> compositesIn(const TypePtr& type, int depth = 0);
bool containsCapsule(const TypePtr& type, int depth = 0);
TypePtr replaceCapsules(const TypePtr& type, const std::function<Region*(const TypePtr&)>& create, int depth = 0);
bool linear(const TypePtr& type);
bool pinned(const TypePtr& type, int depth = 0);
bool containsMutable(const TypePtr& type, int depth = 0);
bool containsArena(const TypePtr& type, int depth = 0, bool onlyMutable = false);
std::vector<Region*> mutableRegions(const TypePtr& type, int depth = 0);
std::string show(const TypePtr& type);

}
