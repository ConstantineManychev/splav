#pragma once

#include "sema/memory/program.hpp"
#include "sema/memory/suspension.hpp"

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace splav::memory
{

enum class PointKind : uint8_t
{
    Start,
    Define,
    Declare,
    Read,
    Move,
    Borrow,
    Write,
    Overwrite,
    BorrowRegion,
    Use,
    Call,
    Exit,
    End,
    Check,
    Branch,
    Merge,
    Header,
    Back,
    ScopeEnd,
    RegionEnd,
    RegionStart,
    Deferred,
    Defer,
    Spawn,
    Together,
    CapsuleOverwrite,
    AbsorbRegion,
};

bool isAccess(PointKind kind);

struct Binding;
struct Scope;

struct Step
{
    enum class Kind : uint8_t
    {
        Field,
        Index,
        Deref,
        Slice,
    };

    Kind kind = Kind::Field;
    std::string name;

    bool operator==(const Step& other) const;
    bool operator<(const Step& other) const;
};

struct Place
{
    Binding* root = nullptr;
    std::vector<Step> path;
    TypePtr type;
    bool tracked = false;
    Region* region = nullptr;
    bool writable = false;
    const Node* node = nullptr;
    std::vector<Region*> pathRegions;
    bool readOnly = false;
    bool viaShared = false;
    std::shared_ptr<Place> capsuleBase;
    const TypeDecl* capsuleDecl = nullptr;

    std::string description(bool english = false) const;
};

using PlacePtr = std::shared_ptr<Place>;

struct PointData
{
    Binding* binding = nullptr;
    PlacePtr place;
    Region* borrow = nullptr;
    Region* region = nullptr;
    std::vector<Binding*> bindings;
    Scope* scope = nullptr;
    std::string exit;
    std::string form;
    std::string anchor;
    bool fromDeferred = false;
    bool spawn = false;
    bool through = false;
    bool assignment = false;
    FunctionDecl* function = nullptr;
    const Node* expression = nullptr;
};

struct Point
{
    size_t number = 0;
    PointKind kind = PointKind::Start;
    Site site;
    PointData data;
    std::vector<Point*> next;
    std::vector<Point*> previous;
};

struct Binding
{
    uint64_t number = 0;
    std::string name;
    TypePtr type;
    bool mutableAccess = false;
    const Node* node = nullptr;
    Scope* scope = nullptr;
    bool temporary = false;
    bool parameter = false;
    bool linear = false;
    bool tracks = false;
    bool readOnly = false;
    Region* reg = nullptr;
    Region* capture = nullptr;
    std::vector<Region*> blocks;
    bool mutableOutside = false;
    bool fromCopy = false;
};

struct Value
{
    TypePtr type;
    const Node* node = nullptr;
    size_t start = 0;
    PlacePtr place;
    bool tracked = false;
    bool readOnly = false;
    bool fromCopy = false;
};

struct LoopInfo
{
    std::optional<std::string> label;
    std::vector<Point*> exits;
    std::vector<Point*> continues;
    const Node* node = nullptr;
    Point* header = nullptr;
};

struct Scope
{
    std::string kind;
    const Node* node = nullptr;
    std::vector<Binding*> bindings;
    std::vector<const Node*> deferred;
    Region* region = nullptr;
    LoopInfo* loop = nullptr;
};

struct ConstraintData
{
    FunctionDecl* function = nullptr;
    Site reason;
    std::pair<Region*, Region*> pair{nullptr, nullptr};
    bool hasPair = false;
    Binding* binding = nullptr;
    PlacePtr place;
    const Node* returnNode = nullptr;
    Region* context = nullptr;
    const Parameter* parameter = nullptr;
    const TypeDecl* typeDecl = nullptr;
    bool present = false;
};

struct Constraint
{
    Region* large = nullptr;
    Region* small = nullptr;
    Site site;
    std::string kind;
    ConstraintData data;
    size_t number = 0;
};

struct Range
{
    Region* region = nullptr;
    size_t start = 0;
    size_t end = 0;
};

struct Note
{
    Site site;
    std::string text;
    Unit* unit = nullptr;
};

struct Finding
{
    Unit* unit = nullptr;
    Site site;
    uint16_t code = 0;
    std::string message;
    std::vector<Note> notes;
    std::string anchor;
};

class Analysis;

constexpr int INSTANCE_LIMIT = 64;

struct InstanceRecord
{
    std::vector<Region*> fresh;
    std::vector<Contract> contract;
};

struct InstanceState
{
    std::set<std::string> started;
    std::map<std::string, InstanceRecord> records;
    std::map<const FunctionDecl*, std::set<std::pair<uint16_t, uint32_t>>> bases;
    int depth = 0;
};

struct Findings
{
    std::vector<Finding> items;
    std::vector<Analysis*> nested;
    std::shared_ptr<InstanceState> instances;
    std::shared_ptr<SuspensionGraph> suspension;
};

struct BranchRequirement
{
    Region* region = nullptr;
    const Node* argument = nullptr;
    const Node* call = nullptr;
    std::string kind;
};

struct Capture
{
    Binding* outer = nullptr;
    Binding* proxy = nullptr;
    std::set<std::string> kinds;
    Region* region = nullptr;
};

struct Unsupported
{
    std::string reason;
};

class Analysis
{
public:
    Analysis(Program& program, FunctionDecl& function, Findings& findings, Analysis* parent = nullptr,
        const TypeMap* instance = nullptr);

    void run();

    Program& program;
    FunctionDecl& function;
    Unit* unit;
    std::string_view source;
    Findings& findings;
    Analysis* parent;
    std::deque<Point> pointStore;
    std::vector<Point*> points;
    std::vector<Constraint> constraints;
    std::vector<Range> ranges;
    std::vector<Region*> borrows;
    std::vector<Binding*> bindings;
    std::set<std::pair<Region*, Region*>> known;
    std::vector<Region*> blocks;
    std::vector<Region*> valueRegions;
    std::vector<Region*> capsules;
    std::vector<BranchRequirement> branchRequirements;
    std::vector<std::pair<size_t, std::string>> unsupported;
    std::vector<Capture> captures;
    Point* exitPoint = nullptr;

    bool intersects(const Place& first, const Place& second) const;
    std::string text(const Node* node) const;
    std::string say(std::string_view russian, std::string_view english) const;

private:
    friend struct Evaluator;

    void error(Site site, uint16_t code, std::string message, std::vector<Note> notes = {}, std::string anchor = {});
    void note(const Node* node, const std::string& what);
    Point* point(PointKind kind, Site site = {}, PointData data = {});
    void link(Point* from, Point* to);
    void constrain(
        Region* large, Region* small, Site site, const std::string& kind = "подтип", const ConstraintData& data = {});
    Region* newCapsule(const std::string& name, Site site, Region* source = nullptr, Region* support = nullptr);
    TypePtr freshCapsules(const TypePtr& type, Site site, const std::string& name, Region* support = nullptr);
    TypePtr placeCapsules(
        const Place& base, const std::vector<Step>& path, const TypePtr& type, Site site, Region* support);
    void endCapsules(const Place& place, Point* point, bool resetCache = false);
    void subtype(const TypePtr& sub, const TypePtr& super, Site site, const std::string& kind = "подтип",
        const ConstraintData& data = {});
    void equal(
        const TypePtr& first, const TypePtr& second, Site site, const std::string& kind, const ConstraintData& data);
    TypePtr fresh(const TypePtr& type, Site site, const std::string& name = "привязка");
    void hold(const std::optional<Value>& value, size_t point, const Node* node = nullptr);
    size_t currentNumber() const;
    Scope* enter(const std::string& kind, const Node* node, Region* region = nullptr, LoopInfo* loop = nullptr);
    void account(Binding* binding);
    void declare(Binding* binding, const Node* node, PointKind kind = PointKind::Define);
    Binding* newBinding(const std::string& name, TypePtr type, bool mutableAccess, const Node* node, Scope* scope,
        bool temporary = false, bool parameter = false);
    Binding* findBinding(const std::string& name);
    Binding* capture(Binding* outer);
    void markCapture(Binding* binding, const std::string& kind);
    void exitTo(Scope* target, Site site, const std::string& kind);
    void closeScope(Scope* scope, Site site, const std::string& kind);
    void leaveScope(Site site);
    bool emptyResult(const TypePtr& type) const;
    void addKnown(const TypePtr& type);
    std::vector<std::pair<Region*, Region*>> soundnessFacts(const TypePtr& type);

    void block(const Node* node, const std::string& kind = "блок", Region* region = nullptr);
    void statement(const Node* node);
    void bindingStatement(const Node* node);
    Binding* bindValue(const std::string& name, bool mutableAccess, std::optional<Value> value, const Node* node,
        TypePtr type = nullptr);
    void assignment(const Node* node);
    bool global(const std::string& name) const;
    void checkWrite(const Place& place, const Node* node, const std::string& action = {});
    void destructure(const Node* target, const std::optional<Value>& value, const Node* node);
    void returnStatement(const Node* node);
    void hang(const Value& value, const Node* operand, const std::string& consumer);
    void recordSuspension(SuspensionEntry entry);
    void recordValueCall(const Node* node, const Node* callee);
    void checkFrame(const TypePtr& type, const Node* node, const std::string& where);
    void ordinaryObject(const TypePtr& type, const Node* node);
    void abandonPending(const Node* exit, const std::string& kind, std::ptrdiff_t bound = -1);
    void jump(const Node* node);
    void ifStatement(const Node* node);
    bool bound(const std::string& name) const;
    bool mentionsBindings(const Node* node) const;
    std::optional<bool> comptimeDecision(const Node* node) const;
    void merge(const std::vector<Point*>& ends, const Node* node);
    std::tuple<Point*, Point*, std::vector<std::tuple<std::string, Value, bool>>> condition(const Node* node);
    Point* mergePoint(const std::vector<Point*>& ends, const Node* node);
    void loop(const Node* node);
    TypePtr iterationElement(const TypePtr& type, const Node* node);
    TypePtr methodResult(FunctionDecl& method, const TypePtr& receiver);
    void bindLoopPattern(const Node* pattern, const Value& value);
    void region(const Node* node);
    void through(const Node* node);
    void defer(const Node* node);
    std::vector<Binding*> consumed(const Node* expression);
    void spawn(const Node* node);
    TypePtr resolveType(const Node* node, const std::string& role = "привязка");

    Value evaluateForMatch(const Node* node);
    std::vector<std::tuple<std::string, Value, bool>> patternBindings(const Node* pattern, const Value& value);
    std::tuple<std::string, Region*, bool> matchMode(const Value& value);
    void collectBindings(const Node* pattern, TypePtr type, const Value& value,
        std::vector<std::tuple<std::string, Value, bool>>& into, const std::tuple<std::string, Region*, bool>& mode,
        bool top = true);
    std::vector<TypePtr> variantFields(const TypePtr& type, const std::string& name);
    Value bindingValue(const TypePtr& type, const Value& value, const Node* pattern,
        const std::tuple<std::string, Region*, bool>& mode);

    PlacePtr place(const Node* node);
    bool pathNotValue(const Node* node);
    bool moduleFunction(const Node* node);
    bool looksLikeType(const Node* node);
    TypeDecl* findType(const std::string& name);
    PlacePtr temporaryPlace(const Node* node);
    PlacePtr dereference(PlacePtr base, const Node* node, bool explicitly = false);
    TypePtr fieldType(const TypePtr& type, const std::string& name, const Node* node);
    std::vector<Note> pinNote(TypePtr type);
    void overwriteCapsuleByReference(const Place& place, const Node* node);
    PlacePtr breakCapsule(const PlacePtr& place, const Node* node, const std::string& action);
    Value read(PlacePtr place, const Node* node, const std::string& mode = "значение");

    Value evaluate(
        const Node* node, TypePtr expected = nullptr, const std::string& mode = "значение", bool mutableAccess = false);
    Value evaluateInner(const Node* node, const TypePtr& expected, const std::string& mode, bool mutableAccess);
    Value literal(const Node* node, const TypePtr& expected);
    Value name(const Node* node, const TypePtr& expected, const std::string& mode, bool mutableAccess);
    Value globalValue(const std::string& name, const Node* node, const TypePtr& expected, Unit* module);
    Value constantValue(Constant& constant, const Node* node);
    TypePtr constantType(Constant& constant);
    TypePtr findVariant(const std::string& name, const TypePtr& expected, Unit* module);
    std::vector<TypePtr> resultFields(const TypePtr& type);
    Value variantValue(
        const TypePtr& type, const std::string& name, const std::vector<const Node*>& arguments, const Node* node);
    Value iterationSource(PlacePtr place, const Node* node, bool mutableAccess);
    Value member(const Node* node, const TypePtr& expected, const std::string& mode, bool mutableAccess);
    Value moduleMember(Unit* module, const std::string& name, const Node* node, const TypePtr& expected);
    Value typeMember(const TypePtr& type, const std::string& name, const Node* node, const TypePtr& expected);
    Value index(const Node* node, const TypePtr& expected, const std::string& mode, bool mutableAccess);
    Value slice(const Node* node, const TypePtr& expected);
    Value reference(const Node* node, const TypePtr& expected);
    Value borrow(PlacePtr place, bool mutableAccess, const Node* node, bool slice = false);
    Value prefix(const Node* node, const TypePtr& expected, const std::string& mode);
    Value attempt(const Node* node, const TypePtr& expected);
    Value binary(const Node* node, const TypePtr& expected);
    Value logic(const Node* node);
    Value compoundLiteral(const Node* node, const TypePtr& expected);
    Value match(const Node* node, const TypePtr& expected, const std::string& mode);
    Value together(const Node* node, const TypePtr& expected);
    void checkSimultaneity(const std::vector<std::vector<Region*>>& groups, const std::string& kind);
    Value closure(const Node* node, const TypePtr& expected);
    void runClosure(bool copy);
    static const Binding* singleReference(const std::vector<Capture>& captures);
    TypePtr closureResult() const;
    Value call(const Node* node, const TypePtr& expected, const std::string& mode);
    Value callType(const TypePtr& pattern, const Node* node, const TypePtr& expected);
    Value callMethod(PlacePtr place, const std::string& name, const std::vector<const Node*>& arguments,
        const Node* node, const TypePtr& expected, const std::string& mode = "значение");
    Value callByType(const TypePtr& type, const std::string& name, const std::vector<const Node*>& arguments,
        const Node* node, const TypePtr& expected);
    Value sliceMethod(PlacePtr place, const std::string& name, const std::vector<const Node*>& arguments,
        const Node* node, const TypePtr& expected);
    Value regionMethod(
        PlacePtr place, const std::string& name, const std::vector<const Node*>& arguments, const Node* node);
    Value traitMethod(PlacePtr place, const std::vector<const Node*>& arguments, const Node* node);
    Value callFunction(FunctionDecl& callee, PlacePtr receiver, const std::vector<const Node*>& arguments,
        const Node* node, const TypePtr& owner, const TypePtr& expected, const std::string& mode = "значение");
    void checkChannelType(const TypePtr& type, const Node* node, FunctionDecl& callee);
    Value packArgument(const Node* argument);
    Value passReceiver(const Parameter& parameter, PlacePtr place, const Node* node);
    static std::set<std::string> boundNames(const TypeMap& types);
    void freshenBound(TypeMap& types, const std::set<std::string>& earlier, const Node* node);
    void unify(const TypePtr& pattern, const TypePtr& type, TypeMap& types);
    bool typeParameterOf(const FunctionDecl& callee, const Parameter& parameter) const;
    std::vector<std::string> substitutionParameters(const FunctionDecl& callee) const;
    std::pair<std::vector<Finding>, std::vector<Contract>> checkInstance(FunctionDecl& callee, const TypeMap& types);
    void instantiate(FunctionDecl& callee, const TypeMap& types, const Node* call, const RegionMap& theta);
    void applyInstanceContract(FunctionDecl& callee, const InstanceRecord& record,
        const std::vector<Region*>& callRegions, const RegionMap& theta, const Node* call);
    InstanceState& instanceState();
    Value allocate(const std::vector<const Node*>& arguments, const Node* node);
    Value make(TypePtr type, const Node* node, size_t start) const;

    std::vector<Scope*> scopes;
    std::deque<Scope> scopeStore;
    std::deque<Binding> bindingStore;
    std::deque<LoopInfo> loopStore;
    std::deque<FunctionDecl> closureStore;
    std::vector<std::unique_ptr<Analysis>> children;
    Point* current = nullptr;
    bool inDeferred = false;
    bool inSpawn = false;
    bool inTogether = false;
    bool copyCapture = false;
    std::vector<Region*> contexts;
    std::vector<std::pair<std::pair<Binding*, std::vector<Step>>, TypePtr>> placeCapsuleCache;
    std::vector<Point*> functionExits;
    struct Pending
    {
        const Node* operand;
        std::string consumer;
        std::ptrdiff_t depth;
    };
    std::vector<Pending> pending;
    std::set<const Node*> abandoned;
    std::vector<TypePtr> closureResults;
    TypeMap typeArguments;
    TypeMap instanceTypes;
    TypePtr declaredResult;
};

std::string regionName(const Region* region, bool english);

}
