#include "tp/builder.hpp"
#include "tp/constants.hpp"
#include "tp/layout.hpp"

#include "sema/checker.hpp"
#include "sema/declarations.hpp"
#include "sema/literal_fold.hpp"
#include "sema/naming.hpp"
#include "sema/syntax_view.hpp"
#include "syntax/lexer.hpp"
#include "syntax/literals.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace splav::tp
{

namespace
{

using enum SyntaxKind;
using SourceModule = splav::Module;
using Bindings = std::map<std::string, TypePtr>;

constexpr std::string_view UNIQUE_TYPE = "Уник";
constexpr std::string_view RANGE_TYPE = "Диапазон";
constexpr std::string_view RESULT_NAME = "Итог";
constexpr size_t INSTANCE_DEPTH_LIMIT = 64;

size_t typeDepth(const TypePtr& type)
{
    if (!type)
    {
        return 0;
    }
    size_t deepest = typeDepth(type->inner);
    for (const TypePtr& argument : type->arguments)
    {
        deepest = std::max(deepest, typeDepth(argument));
    }
    return deepest + 1;
}

TypePtr sizeType()
{
    return builtinType("разм");
}

TypePtr booleanType()
{
    return builtinType("бул");
}

TypePtr voidType()
{
    return builtinType("пусто");
}

bool literalKind(const TypePtr& type)
{
    return type && (type->kind == TypeKind::LiteralInteger || type->kind == TypeKind::LiteralFloat);
}

TypePtr settledLiteral(const TypePtr& type)
{
    if (type && type->kind == TypeKind::LiteralInteger)
    {
        return builtinType("ц64");
    }
    if (type && type->kind == TypeKind::LiteralFloat)
    {
        return builtinType("в64");
    }
    return type;
}

bool numericLike(const TypePtr& type)
{
    return isNumeric(type) || (type && type->kind == TypeKind::Vector);
}

bool isUnique(const TypePtr& type)
{
    return type && type->kind == TypeKind::Named && type->decl->key == UNIQUE_TYPE && type->arguments.size() == 1;
}

bool valueParameters(const FunctionInfo& function)
{
    for (const SyntaxNodeView& list : {function.signature.node(ParamList), function.signature.node(ComptimeParamList)})
    {
        if (!list)
        {
            continue;
        }
        for (const SyntaxNodeView& parameter : list.nodes())
        {
            const std::vector<SyntaxNodeView> parts = parameter.nodes();
            const std::optional<SyntaxToken> bound = parts.empty() ? std::nullopt : parts.back().token(Identifier);
            const bool type = bound && nameKey(bound->text) == "тип";
            if (parameter.hasToken(KwComptime) && !type && (parts.empty() || parts.back().kind() == NameExpr) && bound
                && builtinType(nameKey(bound->text))->kind != TypeKind::Unknown)
            {
                return true;
            }
        }
    }
    return false;
}

bool declaresTypeResult(const SyntaxNodeView& signature)
{
    bool afterArrow = false;
    bool found = false;
    signature.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
    {
        if (token)
        {
            afterArrow = afterArrow || token->kind == Arrow;
            return;
        }
        if (afterArrow && child.kind() == NameExpr)
        {
            const std::optional<SyntaxToken> name = child.token(Identifier);
            found = found || (name && nameKey(name->text) == nameKey("тип"));
        }
    });
    return found;
}

bool hasOwnComptimeParameters(const FunctionInfo& function)
{
    const SyntaxNodeView list = function.signature.node(ParamList);
    if (!list)
    {
        return false;
    }
    const std::vector<SyntaxNodeView> parameters = list.nodes();
    return std::any_of(parameters.begin(), parameters.end(),
        [](const SyntaxNodeView& parameter) { return parameter.hasToken(KwComptime); });
}

bool hasComptimeParameters(const FunctionInfo& function)
{
    return function.signature.node(ComptimeParamList) || !function.ownerParameters.empty()
        || (function.owner != nullptr && !function.owner->parameters.empty()) || hasOwnComptimeParameters(function);
}

struct Instance
{
    const FunctionInfo* function = nullptr;
    Bindings bindings;
    std::string name;
};

struct ConstantRequest
{
    SourceModule* module = nullptr;
    SyntaxNodeView item;
    std::string key;
    std::string name;
};

struct Frame
{
    bool function = false;
    bool loop = false;
    std::string label;
    std::vector<uint32_t> cleanups;
};

struct Ownership
{
    std::shared_ptr<splav::Program> sources;
    std::shared_ptr<Typer> analysis;
};

class Builder
{
public:
    Builder(std::shared_ptr<splav::Program> owner, SourceModule& entry, const EvaluatorFactory& evaluators)
        : factory(evaluators), program(std::move(owner)),
          analysis(std::make_shared<Typer>(*program, entry, evaluators)), typer(*analysis),
          declarations(typer.declarations())
    {
    }

    Program build()
    {
        for (SourceModule* source : declarations.order)
        {
            if (source->kind == ModuleKind::Source && !source->library)
            {
                enqueueModule(*source);
            }
        }
        while (!pending.empty() || !pendingConstants.empty())
        {
            if (!pending.empty())
            {
                const Instance next = pending.front();
                pending.pop_front();
                buildFunction(next);
            }
            else
            {
                const ConstantRequest next = pendingConstants.front();
                pendingConstants.pop_front();
                buildConstant(next);
            }
        }
        std::sort(result.functions.begin(), result.functions.end(),
            [](const Function& left, const Function& right) { return left.name < right.name; });
        std::sort(result.constants.begin(), result.constants.end(),
            [](const Constant& left, const Constant& right) { return left.name < right.name; });
        collectTypes();
        for (auto& [name, methods] : comparisons)
        {
            result.comparisons.push_back(std::move(methods));
        }
        for (auto& [name, methods] : traits)
        {
            result.traits.push_back(tp::TraitEntry{name, std::move(methods)});
        }
        for (auto& [name, table] : tables)
        {
            result.tables.push_back(std::move(table));
        }
        result.owner = std::make_shared<const Ownership>(Ownership{program, analysis});
        return std::move(result);
    }

private:
    void enqueueModule(SourceModule& source)
    {
        const SyntaxNodeView root(source.root.get(), 0);
        for (const SyntaxNodeView& item : root.nodes())
        {
            if (item.kind() == FunctionDecl)
            {
                enqueueRoot(source, item);
            }
            else if (item.kind() == ImplDecl)
            {
                if (const SyntaxNodeView list = item.node(MethodList))
                {
                    for (const SyntaxNodeView& member : list.nodes())
                    {
                        if (member.kind() == FunctionDecl)
                        {
                            enqueueRoot(source, member);
                        }
                    }
                }
            }
            else if (item.kind() == ConstDecl)
            {
                if (const std::optional<SyntaxToken> name = item.token(Identifier))
                {
                    enqueueConstant(source, item, nameKey(name->text));
                }
            }
        }
    }

    void enqueueRoot(SourceModule& source, const SyntaxNodeView& item)
    {
        for (const FunctionInfo& function : declarations.functions)
        {
            if (function.module == &source && function.item.offset() == item.offset()
                && !hasComptimeParameters(function))
            {
                enqueue(function, {});
                return;
            }
        }
    }

    std::string instanceName(const FunctionInfo& function, const Bindings& bindings) const
    {
        std::string name = function.module->name + "::";
        if (function.owner != nullptr)
        {
            name += function.owner->display + ".";
        }
        else if (!function.builtinOwner.empty())
        {
            name += function.builtinOwner + ".";
        }
        name += function.display;
        std::string arguments;
        for (const auto& [key, type] : bindings)
        {
            arguments += (arguments.empty() ? "" : ", ") + key + " = " + typeName(type);
        }
        return arguments.empty() ? name : name + "[" + arguments + "]";
    }

    std::string enqueue(const FunctionInfo& function, const Bindings& bindings)
    {
        std::string name = instanceName(function, bindings);
        if (queued.insert(name).second)
        {
            pending.push_back(Instance{&function, bindings, name});
        }
        return name;
    }

    std::string enqueueConstant(SourceModule& source, const SyntaxNodeView& item, const std::string& key)
    {
        const std::string name = source.name + "::" + key;
        if (constantNames.insert(name).second)
        {
            pendingConstants.push_back(ConstantRequest{&source, item, key, name});
        }
        return name;
    }

    void reset()
    {
        localIds.clear();
        frames.clear();
        selfLocal = NO_LOCAL;
        captures.clear();
        boundaries.clear();
    }

    void buildConstant(const ConstantRequest& request)
    {
        reset();
        facts = typer.constant(*request.module, request.item);
        if (!facts.result)
        {
            return;
        }
        module = request.module;
        Function scratch;
        current = &scratch;
        SyntaxNodeView initializer;
        for (const SyntaxNodeView& part : request.item.nodes())
        {
            if (part.kind() != Attribute)
            {
                initializer = part;
            }
        }
        Constant constant;
        constant.name = request.name;
        constant.module = request.module->name;
        constant.type = settledLiteral(facts.result);
        const std::optional<ConstantValue> value =
            evaluatorFor(*request.module).constantOf(request.key, *request.module);
        constant.value = value ? materialize(*value, constant.type, initializer.offset(), typer)
                               : error(initializer, "значение `конст` не вычисляется при сборке");
        result.constants.push_back(std::move(constant));
    }

    void buildFunction(const Instance& instance)
    {
        reset();
        const FunctionInfo& info = *instance.function;
        facts = typer.function(info, instance.bindings);
        activeBindings = instance.bindings;
        module = info.module;
        Function built;
        built.name = instance.name;
        built.module = info.module->name;
        built.foreignHeader = info.module->kind == ModuleKind::CHeader;
        built.valueParameters = valueParameters(info);
        built.regionParameter = info.requiresRegion;
        const SyntaxNodeView body = info.item.node(Block);
        built.external = info.builtin || !body;
        built.builtin = info.builtin;
        built.approximate = hasAttribute(info.item, nameKey("Приближённо"));
        built.noBuiltins = hasAttribute(info.item, nameKey("БезВстроенных"));
        built.suspends = hasAttribute(info.item, nameKey("Приостанавливается"));
        built.symbol = attributeText(info.item, nameKey("Символ"));
        if (const SyntaxNodeView signature = info.item.node(Signature); signature && signature.hasToken(KwExtern))
        {
            const std::optional<SyntaxToken> abi = signature.token(String);
            built.foreign = abi ? decodeString(abi->text) : std::string();
        }
        built.test = hasAttribute(info.item, nameKey("Тест"));
        current = &built;
        frames.push_back(Frame{true, false, {}, {}});
        declareParameters(info);
        built.result = facts.result ? facts.result : voidType();
        if (!built.external)
        {
            built.body = block(body);
        }
        else
        {
            built.body = make(Op::Block, voidType(), body);
        }
        settle(built.body);
        for (Cleanup& cleanup : built.cleanups)
        {
            settle(cleanup.body);
        }
        requireTables(built.body);
        for (const Cleanup& cleanup : built.cleanups)
        {
            requireTables(cleanup.body);
        }
        result.functions.push_back(std::move(built));
    }

    void declareParameters(const FunctionInfo& function)
    {
        const SyntaxNodeView list = function.signature.node(ParamList);
        if (!list)
        {
            return;
        }
        for (const SyntaxNodeView& parameter : list.nodes())
        {
            if (parameter.kind() != Param || parameter.hasToken(KwComptime) || parameter.hasToken(Ellipsis))
            {
                continue;
            }
            if (parameter.hasToken(KwSelf))
            {
                TypePtr type = facts.self ? facts.self : unknownType();
                if (parameter.hasToken(Amp))
                {
                    type = referenceTo(type, parameter.hasToken(KwMut));
                }
                selfLocal = addLocal("сам", type, parameter.hasToken(KwMut));
                current->parameters.push_back(selfLocal);
            }
            else if (const std::optional<SyntaxToken> name = parameter.token(Identifier))
            {
                current->parameters.push_back(declare(*name, false));
            }
        }
    }

    uint32_t addLocal(std::string name, TypePtr type, bool mutableBinding)
    {
        current->locals.push_back(Local{std::move(name), std::move(type), mutableBinding});
        return static_cast<uint32_t>(current->locals.size() - 1);
    }

    uint32_t declare(const SyntaxToken& name, bool mutableBinding)
    {
        const auto found = facts.locals.find(name.offset);
        const TypePtr type = found != facts.locals.end() ? found->second : unknownType();
        const uint32_t id = addLocal(normalizedName(name.text), settledLiteral(type), mutableBinding);
        localIds[name.offset] = id;
        return id;
    }

    static Node make(Op op, TypePtr type, const SyntaxNodeView& at, std::string text = {})
    {
        Node node;
        node.op = op;
        node.type = std::move(type);
        node.offset = at ? at.offset() : 0;
        node.text = std::move(text);
        return node;
    }

    static Node wrap(Op op, TypePtr type, Node child, std::string text = {})
    {
        Node node;
        node.op = op;
        node.type = std::move(type);
        node.offset = child.offset;
        node.text = std::move(text);
        node.children.push_back(std::move(child));
        return node;
    }

    static Node error(const SyntaxNodeView& at, std::string reason)
    {
        return make(Op::Error, unknownType(), at, std::move(reason));
    }

    TypePtr typeOf(const SyntaxNodeView& node) const
    {
        const auto found = facts.types.find(nodeKey(node));
        return found != facts.types.end() ? found->second : unknownType();
    }

    const CallFact* callAt(const SyntaxNodeView& node) const
    {
        const auto found = facts.calls.find(nodeKey(node));
        return found != facts.calls.end() ? &found->second : nullptr;
    }

    const CallFact* operatorAt(const SyntaxNodeView& node) const
    {
        const auto found = facts.operators.find(nodeKey(node));
        return found != facts.operators.end() ? &found->second : nullptr;
    }

    const NameFact* nameAt(const SyntaxNodeView& node) const
    {
        const auto found = facts.names.find(nodeKey(node));
        return found != facts.names.end() ? &found->second : nullptr;
    }

    static void retype(Node& node, const TypePtr& type)
    {
        if (!literalKind(node.type))
        {
            return;
        }
        node.type = type;
        for (Node& child : node.children)
        {
            retype(child, type);
        }
    }

    static Node deref(Node node)
    {
        while (node.type && node.type->kind == TypeKind::Reference)
        {
            const TypePtr inner = node.type->inner;
            node = wrap(Op::Deref, inner, std::move(node));
        }
        return node;
    }

    static Node convert(Node node, const TypePtr& type, Conversion conversion, std::string note = {})
    {
        Node built = wrap(Op::Convert, type, std::move(node), std::move(note));
        built.conversion = conversion;
        return built;
    }

    static Node dereferenced(const TypePtr& type, Node node, Conversion conversion)
    {
        Node built = wrap(Op::Deref, type, std::move(node));
        built.conversion = conversion;
        return built;
    }

    static Node coerce(Node node, const TypePtr& target)
    {
        const TypePtr from = node.type;
        if (!from || !target || from->kind == TypeKind::Unknown || target->kind == TypeKind::Unknown
            || sameType(from, target))
        {
            return node;
        }
        if (from->kind == TypeKind::Never)
        {
            return convert(std::move(node), target, Conversion::Never);
        }
        if (isDyn(target))
        {
            return node;
        }
        if (literalKind(from) && (numericLike(target) || literalKind(target)))
        {
            retype(node, target);
            return node;
        }
        if (target->kind == TypeKind::Optional && from->kind != TypeKind::Optional
            && !(from->kind == TypeKind::Reference && from->inner->kind == TypeKind::Optional))
        {
            return convert(coerce(std::move(node), target->inner), target, Conversion::Some);
        }
        if (from->kind == TypeKind::Reference && target->kind != TypeKind::Reference
            && target->kind != TypeKind::Pointer && copiedThroughReference(from->inner))
        {
            return coerce(deref(std::move(node)), target);
        }
        if (target->kind == TypeKind::Reference && from->kind == TypeKind::Function)
        {
            const TypePtr borrowed = referenceTo(from, target->mutableAccess);
            return coerce(wrap(Op::Borrow, borrowed, std::move(node), target->mutableAccess ? "изм" : ""), target);
        }
        return coerceSameShape(std::move(node), from, target);
    }

    static bool copiedThroughReference(const TypePtr& type)
    {
        switch (type->kind)
        {
        case TypeKind::Reference:
        case TypeKind::Array:
        case TypeKind::Tuple:
        case TypeKind::Optional:
        case TypeKind::Vector:
            return false;
        case TypeKind::Named:
            return type->decl->kind == DeclKind::Enum
                && std::all_of(type->decl->variants.begin(), type->decl->variants.end(),
                    [](const VariantDecl& variant) { return variant.payload.empty(); });
        default:
            return true;
        }
    }

    static Node rejected(Node node, const TypePtr& target)
    {
        Node failed = convert(
            std::move(node), unknownType(), Conversion::Rejected, "нет неявного приведения к " + typeName(target));
        failed.op = Op::Error;
        return failed;
    }

    static Node coerceSameShape(Node node, const TypePtr& from, const TypePtr& target)
    {
        if (from->kind == TypeKind::Reference && target->kind == TypeKind::Reference)
        {
            const TypePtr left = from->inner;
            const TypePtr right = target->inner;
            const bool callable = left->kind == TypeKind::Function && right->kind == TypeKind::Function;
            if (target->mutableAccess && !from->mutableAccess && !callable)
            {
                return rejected(std::move(node), target);
            }
            if (sameType(left, right))
            {
                return convert(std::move(node), target, Conversion::ShareReference);
            }
            if (left->kind == TypeKind::Array && right->kind == TypeKind::Slice)
            {
                return rejected(std::move(node), target);
            }
            if (isDyn(right))
            {
                return convert(std::move(node), target, Conversion::Dynamic);
            }
            if (left->kind == TypeKind::Function && right->kind == TypeKind::Function)
            {
                return convert(std::move(node), target, Conversion::Function);
            }
            return convert(std::move(node), target, Conversion::Reference);
        }
        if (from->kind == TypeKind::Slice && target->kind == TypeKind::Slice)
        {
            if (target->mutableAccess && !from->mutableAccess)
            {
                return rejected(std::move(node), target);
            }
            return convert(
                std::move(node), target, from->builtin == SENTINEL ? Conversion::DropSentinel : Conversion::ShareSlice);
        }
        if (target->kind == TypeKind::Pointer && (from->kind == TypeKind::Reference || from->kind == TypeKind::Pointer))
        {
            return convert(std::move(node), target, Conversion::ToPointer);
        }
        if (from->kind == TypeKind::Function && target->kind == TypeKind::Function)
        {
            return convert(std::move(node), target, Conversion::Function);
        }
        if (from->kind == TypeKind::Tuple && target->kind == TypeKind::Tuple && node.op == Op::Tuple
            && node.children.size() == target->arguments.size())
        {
            for (size_t index = 0; index < node.children.size(); ++index)
            {
                node.children[index] = coerce(std::move(node.children[index]), target->arguments[index]);
            }
            node.type = target;
            return node;
        }
        if (from->kind == TypeKind::Named && target->kind == TypeKind::Named && from->decl == target->decl
            && from->decl->key == RESULT_NAME)
        {
            return convert(std::move(node), target, Conversion::Result);
        }
        return rejected(std::move(node), target);
    }

    Node expression(const SyntaxNodeView& node)
    {
        if (!node)
        {
            return error(node, "нет выражения");
        }
        Node built = raw(node);
        const auto expected = facts.expected.find(nodeKey(node));
        if (expected != facts.expected.end())
        {
            built = coerce(std::move(built), expected->second);
        }
        return built;
    }

    static void settle(Node& node)
    {
        if (literalKind(node.type))
        {
            node.type = settledLiteral(node.type);
        }
        for (Node& child : node.children)
        {
            settle(child);
        }
    }

    Node value(const SyntaxNodeView& node)
    {
        return deref(expression(node));
    }

    Node constantExpression(const SyntaxNodeView& node, const SyntaxNodeView& typed, const Folded& folded)
    {
        const std::optional<uint64_t> magnitude = folded.value.magnitude();
        if (folded.error != FoldError::None || !magnitude)
        {
            return error(node, "выражение из литералов не вычисляется");
        }
        TypePtr type = typeOf(typed);
        const auto expected = facts.expected.find(nodeKey(typed));
        if (literalKind(type) && expected != facts.expected.end() && numericLike(expected->second))
        {
            type = expected->second;
        }
        Node built = make(Op::Literal, type, node, folded.value.text());
        built.literal = Scalar{*magnitude, folded.value.negative()};
        return built;
    }

    Node raw(const SyntaxNodeView& node)
    {
        if (node.kind() != Literal && literalExpression(node))
        {
            return constantExpression(node, node, foldLiteral(node));
        }
        switch (node.kind())
        {
        case Literal:
            return literal(node);
        case NameExpr:
            return name(node);
        case FieldExpr:
            return member(node);
        case CallExpr:
            return call(node);
        case BinaryExpr:
            return binary(node);
        case ComparisonExpr:
            return comparison(node);
        case LogicalExpr:
            return logical(node);
        case NotExpr:
            return wrap(Op::Not, booleanType(), value(node.child(0)));
        case MembershipExpr:
        {
            Node built = make(Op::Member, booleanType(), node);
            for (const SyntaxNodeView& part : node.nodes())
            {
                built.children.push_back(expression(part));
            }
            if (built.children.size() == 2)
            {
                matchMembershipTypes(built.children.front(), built.children.back());
                requireComparisons(stripReferences(built.children.front().type));
            }
            return built;
        }
        case IsExpr:
            return isExpression(node);
        case CastExpr:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            const TypePtr type = typeOf(node);
            Node source = expression(parts.front());
            if (type->kind != TypeKind::Pointer)
            {
                source = deref(std::move(source));
            }
            Node built = wrap(Op::Cast, type, std::move(source));
            built.offset = node.offset();
            return built;
        }
        case PrefixExpr:
            return prefix(node);
        case RefExpr:
            return reference(node);
        case IndexExpr:
            return index(node);
        case ParenExpr:
            return node.nodes().empty() ? make(Op::Tuple, voidType(), node) : expression(node.child(0));
        case TupleExpr:
        {
            Node built = make(Op::Tuple, typeOf(node), node);
            for (const SyntaxNodeView& element : node.nodes())
            {
                built.children.push_back(expression(element));
            }
            if (built.type->kind == TypeKind::Tuple && built.type->arguments.size() == built.children.size())
            {
                for (size_t position = 0; position < built.children.size(); ++position)
                {
                    built.children[position] =
                        coerce(std::move(built.children[position]), built.type->arguments[position]);
                }
            }
            return built;
        }
        case CompoundLiteral:
            return compound(node);
        case MatchExpr:
            return match(node);
        case FunctionExpr:
            return closure(node);
        case RangeExpr:
            return range(node);
        case TogetherExpr:
            return together(node);
        default:
            return error(node, "неподдержанное выражение");
        }
    }

    static std::optional<Scalar> scalarOf(const SyntaxToken& token)
    {
        switch (token.kind)
        {
        case Integer:
            if (const std::optional<uint64_t> magnitude = decodeInteger(token.text))
            {
                return Scalar{*magnitude};
            }
            return std::nullopt;
        case Float:
            return Scalar{decodeFloat(token.text)};
        case Char:
            return Scalar{static_cast<uint64_t>(decodeCharacter(token.text))};
        case Byte:
            return Scalar{static_cast<uint64_t>(decodeByte(token.text))};
        case String:
            return Scalar{decodeString(token.text)};
        case RawString:
            return Scalar{decodeRawString(token.text)};
        case KwTrue:
            return Scalar{true};
        case KwFalse:
            return Scalar{false};
        default:
            return std::nullopt;
        }
    }

    static std::optional<Scalar> patternScalar(const std::vector<SyntaxToken>& tokens, size_t& position)
    {
        const bool negative = position < tokens.size() && tokens[position].kind == Minus;
        position += negative ? 1 : 0;
        if (position >= tokens.size())
        {
            return std::nullopt;
        }
        std::optional<Scalar> scalar = scalarOf(tokens[position++]);
        if (scalar)
        {
            scalar->negative = negative;
        }
        return scalar;
    }

    Node literal(const SyntaxNodeView& node)
    {
        std::string text;
        for (const SyntaxToken& token : node.tokens())
        {
            text += std::string(token.text);
        }
        TypePtr type = typeOf(node);
        const auto expected = facts.expected.find(nodeKey(node));
        if (literalKind(type) && expected != facts.expected.end() && numericLike(expected->second))
        {
            type = expected->second;
        }
        Node built = make(Op::Literal, type, node, text);
        if (const std::optional<SyntaxToken> token = node.firstToken())
        {
            built.literal = scalarOf(*token);
        }
        return built;
    }

    Node localNode(uint32_t id, const SyntaxNodeView& at)
    {
        for (size_t depth = 0; depth < boundaries.size(); ++depth)
        {
            if (id < boundaries[depth]
                && std::find(captures[depth].begin(), captures[depth].end(), id) == captures[depth].end())
            {
                captures[depth].push_back(id);
            }
        }
        Node node = make(Op::Local, current->locals[id].type, at, current->locals[id].name);
        node.index = id;
        return node;
    }

    Node named(const NameFact& fact, const SyntaxNodeView& node)
    {
        switch (fact.kind)
        {
        case NameKind::Local:
        {
            const auto found = localIds.find(fact.declaration);
            return found != localIds.end() ? localNode(found->second, node) : error(node, "неизвестная привязка");
        }
        case NameKind::Self:
            return selfLocal != NO_LOCAL ? localNode(selfLocal, node) : error(node, "`сам` вне метода");
        case NameKind::Constant:
        {
            const std::string constant = enqueueConstant(*fact.module, fact.constant, fact.variant);
            return make(Op::Constant, typeOf(node), node, constant);
        }
        case NameKind::Function:
        {
            if (fact.function == nullptr || hasComptimeParameters(*fact.function))
            {
                return error(node, "обобщённая функция как значение");
            }
            const std::string target = enqueue(*fact.function, {});
            return make(Op::FunctionRef, typeOf(node), node, target);
        }
        case NameKind::Variant:
            return variant(fact.type, fact.variant, {}, node);
        default:
            return error(node, "имя не значение");
        }
    }

    Node name(const SyntaxNodeView& node)
    {
        if (const NameFact* fact = nameAt(node))
        {
            return named(*fact, node);
        }
        return error(node, "имя не разрешено");
    }

    static std::optional<size_t> variantIndex(const TypePtr& type, const std::string& key)
    {
        if (type && type->kind == TypeKind::Optional)
        {
            return key == nameKey("Есть") ? 1 : 0;
        }
        if (!type || type->kind != TypeKind::Named || type->decl->kind != DeclKind::Enum)
        {
            return std::nullopt;
        }
        for (size_t index = 0; index < type->decl->variants.size(); ++index)
        {
            if (type->decl->variants[index].key == key)
            {
                return index;
            }
        }
        return std::nullopt;
    }

    static std::string variantDisplay(const TypePtr& type, size_t index)
    {
        if (type->kind == TypeKind::Optional)
        {
            return index == 1 ? "Есть" : "Ничего";
        }
        return type->decl->variants[index].display;
    }

    std::vector<TypePtr> payloadTypes(const TypePtr& type, size_t index)
    {
        if (type->kind == TypeKind::Optional)
        {
            return index == 1 ? std::vector<TypePtr>{type->inner} : std::vector<TypePtr>{};
        }
        std::vector<std::vector<TypePtr>> variants = typer.variants(type);
        return index < variants.size() ? variants[index] : std::vector<TypePtr>{};
    }

    Node variant(const TypePtr& type, const std::string& key, const std::vector<SyntaxNodeView>& values,
        const SyntaxNodeView& at)
    {
        const TypePtr owner = type && type->kind == TypeKind::Reference ? stripReferences(type) : type;
        const std::optional<size_t> found = variantIndex(owner, key);
        if (!found)
        {
            return error(at, "неизвестный вариант");
        }
        Node built = make(Op::Variant, owner, at, variantDisplay(owner, *found));
        built.index = static_cast<uint32_t>(*found);
        const std::vector<TypePtr> payload = payloadTypes(owner, *found);
        for (size_t position = 0; position < values.size(); ++position)
        {
            Node argument = expression(values[position]);
            if (position < payload.size())
            {
                argument = coerce(std::move(argument), payload[position]);
            }
            built.children.push_back(std::move(argument));
        }
        return built;
    }

    Node member(const SyntaxNodeView& node)
    {
        if (const NameFact* fact = nameAt(node))
        {
            if (fact->kind != NameKind::Module && fact->kind != NameKind::Type)
            {
                return named(*fact, node);
            }
        }
        const std::optional<SyntaxToken> field = node.token(Identifier);
        if (node.nodes().empty() || !field)
        {
            return error(node, "нет поля");
        }
        return fieldOf(expression(node.child(0)), *field, node);
    }

    Node fieldOf(Node object, const SyntaxToken& member, const SyntaxNodeView& node)
    {
        object = deref(std::move(object));
        const std::string key = nameKey(member.text);
        while (isUnique(object.type) && !fieldPosition(object.type, key))
        {
            const TypePtr inner = stripReferences(object.type->arguments.front());
            object = dereferenced(inner, std::move(object), Conversion::Unique);
        }
        if (object.type && object.type->kind == TypeKind::Pointer)
        {
            const TypePtr inner = object.type->inner;
            object = dereferenced(inner, std::move(object), Conversion::Pointer);
        }
        const TypePtr type = object.type;
        if (!type)
        {
            return error(node, "тип объекта неизвестен");
        }
        if ((type->kind == TypeKind::Slice || type->kind == TypeKind::Array || type->kind == TypeKind::Str)
            && key == nameKey("длина"))
        {
            return wrap(Op::Length, sizeType(), std::move(object));
        }
        std::optional<size_t> position;
        if (type->kind == TypeKind::Vector)
        {
            const std::string_view components = "хузв";
            const size_t found = components.find(member.text);
            position = found == std::string_view::npos ? std::nullopt : std::optional<size_t>(found / 2);
        }
        else if (type->kind == TypeKind::Tuple && !member.text.empty()
            && std::all_of(member.text.begin(), member.text.end(), [](char c) { return c >= '0' && c <= '9'; }))
        {
            position = std::stoul(std::string(member.text));
        }
        else
        {
            position = fieldPosition(type, key);
        }
        if (!position)
        {
            return error(node, "нет поля " + std::string(member.text));
        }
        TypePtr fieldType = typeOf(node);
        if (!isKnown(fieldType) && type->kind == TypeKind::Named)
        {
            const std::vector<TypePtr> declared = typer.fields(type);
            if (*position < declared.size())
            {
                fieldType = declared[*position];
            }
        }
        Node built = wrap(Op::Field, fieldType, std::move(object), normalizedName(member.text));
        built.offset = node.offset();
        built.index = static_cast<uint32_t>(*position);
        return built;
    }

    static std::optional<size_t> fieldPosition(const TypePtr& type, const std::string& key)
    {
        if (!type || type->kind != TypeKind::Named || type->decl->kind != DeclKind::Struct)
        {
            return std::nullopt;
        }
        for (size_t index = 0; index < type->decl->fields.size(); ++index)
        {
            if (type->decl->fields[index].key == key)
            {
                return index;
            }
        }
        return std::nullopt;
    }

    bool isValueReceiver(const SyntaxNodeView& object) const
    {
        const NameFact* fact = nameAt(object);
        return fact == nullptr || (fact->kind != NameKind::Module && fact->kind != NameKind::Type);
    }

    static std::optional<SyntaxNodeView> selfParameter(const FunctionInfo& function)
    {
        if (const SyntaxNodeView list = function.signature.node(ParamList))
        {
            for (const SyntaxNodeView& parameter : list.nodes())
            {
                if (parameter.kind() == Param && parameter.hasToken(KwSelf))
                {
                    return parameter;
                }
            }
        }
        return std::nullopt;
    }

    static Node adjustReceiver(Node receiver, const SyntaxNodeView& parameter, const TypeDecl* owner)
    {
        while (isUnique(stripReferences(receiver.type)) && stripReferences(receiver.type)->decl != owner)
        {
            receiver = deref(std::move(receiver));
            const TypePtr inner = stripReferences(receiver.type->arguments.front());
            receiver = dereferenced(inner, std::move(receiver), Conversion::Unique);
        }
        if (!parameter.hasToken(Amp))
        {
            return deref(std::move(receiver));
        }
        const bool mutableAccess = parameter.hasToken(KwMut);
        if (receiver.type && receiver.type->kind == TypeKind::Reference)
        {
            if (receiver.type->mutableAccess && !mutableAccess)
            {
                const TypePtr shared = referenceTo(receiver.type->inner, false);
                return convert(std::move(receiver), shared, Conversion::ShareReference);
            }
            return receiver;
        }
        const TypePtr borrowed = referenceTo(receiver.type, mutableAccess);
        return wrap(Op::Borrow, borrowed, std::move(receiver), mutableAccess ? "изм" : "");
    }

    bool typeArgument(const SyntaxNodeView& value) const
    {
        const NameFact* fact = nameAt(value);
        return fact != nullptr && fact->kind == NameKind::Type;
    }

    std::vector<Node> arguments(const std::vector<SyntaxNodeView>& values, const CallFact* fact)
    {
        std::vector<Node> built;
        const bool generic = fact != nullptr && !fact->bindings.empty();
        for (const SyntaxNodeView& argument : values)
        {
            if (generic && typeArgument(argument))
            {
                continue;
            }
            built.push_back(expression(argument));
        }
        return built;
    }

    Node call(const SyntaxNodeView& node)
    {
        const CallFact* fact = callAt(node);
        if (fact == nullptr)
        {
            return error(node, "вызов не разрешён");
        }
        const SyntaxNodeView callee = node.child(0);
        const SyntaxNodeView list = node.node(ArgList);
        const std::vector<SyntaxNodeView> values = list ? list.nodes() : std::vector<SyntaxNodeView>();
        switch (fact->kind)
        {
        case CalleeKind::Variant:
            return variant(fact->result, fact->name, values, node);
        case CalleeKind::Value:
        {
            Node target = callee.kind() == FieldExpr && isValueReceiver(callee.child(0)) && callee.token(Identifier)
                ? fieldOf(expression(callee.child(0)), *callee.token(Identifier), callee)
                : expression(callee);
            target = deref(std::move(target));
            const TypePtr function = target.type;
            Node built = make(Op::CallValue, fact->result, node);
            built.children.push_back(std::move(target));
            for (size_t position = 0; position < values.size(); ++position)
            {
                Node argument = expression(values[position]);
                if (function && function->kind == TypeKind::Function && position < function->arguments.size())
                {
                    argument = coerce(std::move(argument), function->arguments[position]);
                }
                built.children.push_back(std::move(argument));
            }
            return built;
        }
        case CalleeKind::Intrinsic:
        {
            Node built = make(Op::Intrinsic, typeOf(node), node, fact->name);
            if (const std::optional<SyntaxToken> method = callee.token(Identifier))
            {
                built.offset = method->offset;
            }
            built.children.push_back(deref(expression(callee.child(0))));
            for (Node& argument : arguments(values, fact))
            {
                built.children.push_back(std::move(argument));
            }
            return built;
        }
        case CalleeKind::Dynamic:
        case CalleeKind::Derived:
        {
            Node built = make(
                fact->kind == CalleeKind::Dynamic ? Op::CallDynamic : Op::CallDerived, fact->result, node, fact->name);
            built.children.push_back(expression(callee.child(0)));
            for (Node& argument : arguments(values, fact))
            {
                built.children.push_back(std::move(argument));
            }
            requireComparisons(stripReferences(built.children.front().type));
            return built;
        }
        case CalleeKind::Function:
            break;
        }
        if (compileTimeCall(*fact))
        {
            if (const std::optional<ConstantValue> value = evaluated(node))
            {
                return materialize(*value, typeOf(node), node.offset(), typer);
            }
        }
        return functionCall(node, *fact, callee, values);
    }

    static bool compileTimeCall(const CallFact& fact)
    {
        return fact.function != nullptr && fact.function->builtin
            && (fact.function->key == nameKey("компил_инфо") || fact.function->key == nameKey("компил_цель"));
    }

    Node functionCall(const SyntaxNodeView& node, const CallFact& fact, const SyntaxNodeView& callee,
        const std::vector<SyntaxNodeView>& values)
    {
        if (fact.function == nullptr)
        {
            return error(node, "вызов без цели");
        }
        Bindings bindings;
        for (const auto& [key, type] : fact.bindings)
        {
            if (!isKnown(type))
            {
                return error(node, "не выведен аргумент `" + key + "`");
            }
            if (typeDepth(type) > INSTANCE_DEPTH_LIMIT)
            {
                return error(node, "подстановка глубже " + std::to_string(INSTANCE_DEPTH_LIMIT) + " уровней");
            }
            bindings[key] = type;
        }
        const std::string target = enqueue(*fact.function, bindings);
        Node built = make(Op::Call, fact.result, node, target);
        const std::optional<SyntaxNodeView> self = selfParameter(*fact.function);
        const bool method =
            self && callee.kind() == FieldExpr && isValueReceiver(callee.child(0)) && fact.receiver != nullptr;
        if (method)
        {
            built.children.push_back(adjustReceiver(expression(callee.child(0)), *self, fact.function->owner));
        }
        std::vector<Node> passed = arguments(values, &fact);
        if (!method && self && !passed.empty())
        {
            passed.front() = adjustReceiver(std::move(passed.front()), *self, fact.function->owner);
        }
        for (Node& argument : passed)
        {
            built.children.push_back(std::move(argument));
        }
        return built;
    }

    Node operatorCall(const CallFact& fact, Node left, std::vector<Node> rest, const SyntaxNodeView& at)
    {
        if (fact.function == nullptr)
        {
            return error(at, "оператор без метода");
        }
        if (fact.kind == CalleeKind::Derived || fact.kind == CalleeKind::Dynamic)
        {
            Node built =
                make(fact.kind == CalleeKind::Dynamic ? Op::CallDynamic : Op::CallDerived, fact.result, at, fact.name);
            requireComparisons(stripReferences(left.type));
            built.children.push_back(std::move(left));
            for (Node& argument : rest)
            {
                built.children.push_back(std::move(argument));
            }
            return built;
        }
        Bindings bindings;
        for (const auto& [key, type] : fact.bindings)
        {
            bindings[key] = type;
        }
        Node built = make(Op::Call, fact.result, at, enqueue(*fact.function, bindings));
        if (const std::optional<SyntaxNodeView> self = selfParameter(*fact.function))
        {
            left = adjustReceiver(std::move(left), *self, fact.function->owner);
        }
        built.children.push_back(std::move(left));
        for (Node& argument : rest)
        {
            built.children.push_back(std::move(argument));
        }
        return built;
    }

    Node arithmetic(Node left, const SyntaxToken& operation, Node right, const SyntaxNodeView& node)
    {
        const bool shift = operation.kind == Shl || operation.kind == Shr;
        const bool checked =
            operation.kind == PlusQuestion || operation.kind == MinusQuestion || operation.kind == StarQuestion;
        left = deref(std::move(left));
        right = deref(std::move(right));
        if (checked)
        {
            const auto unwrapped = [](const TypePtr& type)
            { return type && type->kind == TypeKind::Optional ? type->inner : type; };
            const TypePtr operand =
                !literalKind(unwrapped(left.type)) ? unwrapped(left.type) : settledLiteral(unwrapped(right.type));
            retype(left, operand);
            retype(right, operand);
            const TypePtr optional = optionalOf(operand);
            if (left.type->kind == TypeKind::Optional)
            {
                left = coerce(std::move(left), optional);
            }
            if (right.type->kind == TypeKind::Optional)
            {
                right = coerce(std::move(right), optional);
            }
            Node built = make(Op::Binary, optional, node);
            built.offset = operation.offset;
            built.operation = operatorOf(operation.kind);
            built.children.push_back(std::move(left));
            built.children.push_back(std::move(right));
            return built;
        }
        TypePtr type = left.type;
        if (right.type && right.type->kind == TypeKind::Vector)
        {
            type = right.type;
            retype(left, type->inner);
        }
        else if (left.type && left.type->kind == TypeKind::Vector)
        {
            retype(right, left.type->inner);
        }
        else if (!shift)
        {
            if (literalKind(left.type) && !literalKind(right.type))
            {
                retype(left, right.type);
                type = right.type;
            }
            else if (literalKind(right.type) && !literalKind(left.type))
            {
                retype(right, left.type);
            }
        }
        else
        {
            retype(right, builtinType("н32"));
        }
        Node built = make(Op::Binary, type, node);
        built.offset = operation.offset;
        built.operation = operatorOf(operation.kind);
        built.children.push_back(std::move(left));
        built.children.push_back(std::move(right));
        return built;
    }

    static void matchMembershipTypes(Node& value, Node& collection)
    {
        const TypePtr sought = stripReferences(value.type);
        if (collection.op == Op::Range)
        {
            for (Node& bound : collection.children)
            {
                if (bound.op == Op::Literal && value.op != Op::Literal)
                {
                    bound.type = sought;
                }
                else if (value.op == Op::Literal && bound.op != Op::Literal)
                {
                    value.type = bound.type;
                }
            }
            return;
        }
        const TypePtr sequence = stripReferences(collection.type);
        if (value.op == Op::Literal && sequence
            && (sequence->kind == TypeKind::Array || sequence->kind == TypeKind::Slice))
        {
            value.type = stripReferences(sequence->inner);
        }
    }

    Node binary(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> operands = node.nodes();
        const std::vector<SyntaxToken> operators = node.tokens();
        const size_t constant = literalOperands(node);
        Node built = constant > 1 ? constantExpression(node, operands.front(), foldLiteral(node, constant))
                                  : expression(operands.front());
        for (size_t position = std::max<size_t>(constant, 1);
            position < operands.size() && position <= operators.size(); ++position)
        {
            Node right = expression(operands[position]);
            if (const CallFact* fact = operatorAt(operands[position]))
            {
                std::vector<Node> rest;
                rest.push_back(std::move(right));
                built = operatorCall(*fact, std::move(built), std::move(rest), node);
            }
            else
            {
                built = arithmetic(std::move(built), operators[position - 1], std::move(right), node);
            }
        }
        const TypePtr outer = typeOf(node);
        if (literalKind(built.type) && !literalKind(outer) && isKnown(outer))
        {
            retype(built, outer);
        }
        return built;
    }

    static void shareSlices(Node& left, Node& right)
    {
        if (!left.type || !right.type || left.type->kind != TypeKind::Slice || right.type->kind != TypeKind::Slice
            || left.type->mutableAccess == right.type->mutableAccess)
        {
            return;
        }
        Node& writable = left.type->mutableAccess ? left : right;
        const TypePtr shared = left.type->mutableAccess ? right.type : left.type;
        writable = coerce(std::move(writable), shared);
    }

    bool yieldsType(const SyntaxNodeView& node)
    {
        if (node.kind() != CallExpr)
        {
            const TypePtr found = typeOf(node);
            return found && found->kind == TypeKind::Meta;
        }
        const CallFact* fact = callAt(node);
        return fact != nullptr && fact->function != nullptr && declaresTypeResult(fact->function->signature);
    }

    Node comparison(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> operands = node.nodes();
        const std::vector<SyntaxToken> operators = node.tokens();
        if (operands.size() < 2 || operators.empty())
        {
            return error(node, "неполное сравнение");
        }
        if (yieldsType(operands[0]))
        {
            const std::optional<ConstantValue> known = evaluated(node);
            return known ? materialize(*known, booleanType(), node.offset(), typer)
                         : error(node, "сравнение типов не вычисляется при сборке");
        }
        Node left = value(operands[0]);
        Node right = value(operands[1]);
        if (literalKind(left.type) && !literalKind(right.type))
        {
            retype(left, right.type);
        }
        else if (literalKind(right.type) && !literalKind(left.type))
        {
            retype(right, left.type);
        }
        else
        {
            retype(left, settledLiteral(left.type));
            retype(right, left.type);
        }
        if (left.type && left.type->kind == TypeKind::Optional && right.type && right.type->kind != TypeKind::Optional)
        {
            right = coerce(std::move(right), left.type);
        }
        else if (right.type && right.type->kind == TypeKind::Optional && left.type
            && left.type->kind != TypeKind::Optional)
        {
            left = coerce(std::move(left), right.type);
        }
        shareSlices(left, right);
        const SyntaxKind kind = operators.front().kind;
        const bool equality = kind == EqEq || kind == NotEq;
        if (left.type && left.type->kind == TypeKind::Named && right.type
            && !sameType(stripReferences(left.type), stripReferences(right.type)))
        {
            const FunctionInfo* method =
                declarations.method(left.type->decl, "", nameKey(equality ? "равно" : "сравнить"));
            if (method != nullptr && !hasComptimeParameters(*method))
            {
                CallFact fact;
                fact.function = method;
                fact.result = equality ? booleanType() : unknownType();
                std::vector<Node> rest;
                if (right.type->kind != TypeKind::Reference)
                {
                    right = wrap(Op::Borrow, referenceTo(right.type, false), std::move(right));
                }
                rest.push_back(std::move(right));
                Node built = operatorCall(fact, std::move(left), std::move(rest), node);
                if (!equality)
                {
                    built.type = resultOf(*method);
                }
                Node compared = wrap(Op::Compare, booleanType(), std::move(built));
                compared.operation = operatorOf(operators.front().kind);
                return compared;
            }
        }
        requireComparisons(stripReferences(left.type));
        Node built = make(Op::Compare, booleanType(), node);
        built.operation = operatorOf(operators.front().kind);
        built.children.push_back(std::move(left));
        built.children.push_back(std::move(right));
        return built;
    }

    const TypeDecl* preludeTrait(const std::string& name) const
    {
        const Entry* found =
            declarations.prelude != nullptr ? declarations.lookup(declarations.prelude, nameKey(name)) : nullptr;
        return found != nullptr && found->kind == EntryKind::Type ? found->type : nullptr;
    }

    std::string comparisonMethod(const TypePtr& type, const std::string& trait, const std::string& method)
    {
        const TypeDecl* contract = preludeTrait(trait);
        const FunctionInfo* found = declarations.method(type->decl, "", nameKey(method));
        if (contract == nullptr || found == nullptr || !typer.implements(type, contract))
        {
            return {};
        }
        Bindings bindings;
        for (size_t index = 0; index < found->ownerParameters.size() && index < type->arguments.size(); ++index)
        {
            bindings[found->ownerParameters[index]] = type->arguments[index];
        }
        return enqueue(*found, bindings);
    }

    void requireComparisons(const TypePtr& type)
    {
        if (!type || !isKnown(type))
        {
            return;
        }
        if (type->kind == TypeKind::Named)
        {
            const std::string name = typeName(type);
            if (type->decl == nullptr || !comparedTypes.insert(name).second)
            {
                return;
            }
            tp::ComparisonMethods methods{
                name, comparisonMethod(type, "Равенство", "равно"), comparisonMethod(type, "Сравнение", "сравнить")};
            if (!methods.equality.empty() || !methods.ordering.empty())
            {
                comparisons[name] = std::move(methods);
            }
            if (type->decl->kind == DeclKind::Enum)
            {
                for (const std::vector<TypePtr>& payloads : typer.variants(type))
                {
                    for (const TypePtr& payload : payloads)
                    {
                        requireComparisons(payload);
                    }
                }
                return;
            }
            for (const TypePtr& field : typer.fields(type))
            {
                requireComparisons(field);
            }
            return;
        }
        requireComparisons(type->inner);
        for (const TypePtr& argument : type->arguments)
        {
            requireComparisons(argument);
        }
    }

    static TypePtr erased(TypePtr type)
    {
        type = stripReferences(type);
        while (isUnique(type) && !type->arguments.empty())
        {
            type = stripReferences(type->arguments.front());
        }
        return isDyn(type) ? type : TypePtr();
    }

    std::vector<std::string> traitMethods(const TypePtr& dynamic)
    {
        std::vector<std::string> keys;
        const SyntaxNodeView list =
            dynamic->decl != nullptr ? dynamic->decl->node.node(SignatureList) : SyntaxNodeView();
        if (!list)
        {
            return keys;
        }
        for (const SyntaxNodeView& signature : list.nodes())
        {
            for (const SyntaxToken& token : signature.tokens())
            {
                if (token.kind == Identifier)
                {
                    keys.push_back(nameKey(token.text));
                    break;
                }
            }
        }
        return keys;
    }

    std::vector<std::string> requireTrait(const TypePtr& dynamic)
    {
        const std::string name = typeName(dynamic);
        const auto [entry, inserted] = traits.try_emplace(name);
        if (inserted)
        {
            entry->second = traitMethods(dynamic);
        }
        return entry->second;
    }

    void requireTable(TypePtr concrete, const TypePtr& dynamic)
    {
        while (isUnique(concrete) && !concrete->arguments.empty())
        {
            concrete = stripReferences(concrete->arguments.front());
        }
        if (!concrete || !dynamic || isDyn(concrete) || !isKnown(concrete))
        {
            return;
        }
        const std::string trait = typeName(dynamic);
        const std::string type = typeName(concrete);
        if (tables.contains(trait + " " + type))
        {
            return;
        }
        tp::MethodTable table{trait, type, {}};
        for (const std::string& key : requireTrait(dynamic))
        {
            const FunctionInfo* method = concrete->kind == TypeKind::Named
                ? declarations.method(concrete->decl, "", key)
                : declarations.method(nullptr, concrete->builtin, key);
            if (method == nullptr || hasOwnComptimeParameters(*method))
            {
                table.methods.emplace_back();
                continue;
            }
            Bindings bindings;
            for (size_t index = 0; index < method->ownerParameters.size() && index < concrete->arguments.size();
                ++index)
            {
                bindings[method->ownerParameters[index]] = concrete->arguments[index];
            }
            table.methods.push_back(enqueue(*method, bindings));
        }
        tables.emplace(trait + " " + type, std::move(table));
    }

    void requireTables(const Node& node)
    {
        if (node.op == Op::Convert && node.conversion == Conversion::Dynamic && node.children.size() == 1)
        {
            requireTable(stripReferences(node.children.front().type), erased(node.type));
        }
        if (node.op == Op::CallDynamic && !node.children.empty())
        {
            if (const TypePtr dynamic = erased(node.children.front().type))
            {
                requireTrait(dynamic);
            }
        }
        if (node.op == Op::Call && node.children.size() == 1 && isUnique(node.type) && erased(node.type))
        {
            requireTable(stripReferences(node.children.front().type), erased(node.type));
        }
        for (const Node& child : node.children)
        {
            requireTables(child);
        }
    }

    TypePtr resultOf(const FunctionInfo& function)
    {
        const Facts found = typer.function(function, {});
        return found.result ? found.result : voidType();
    }

    Node logical(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> operands = node.nodes();
        const std::vector<SyntaxToken> operators = node.tokens();
        Node built = value(operands.front());
        for (size_t position = 1; position < operands.size() && position <= operators.size(); ++position)
        {
            const Op op = operators[position - 1].kind == KwAnd ? Op::And : Op::Or;
            Node joined = make(op, booleanType(), node);
            joined.children.push_back(std::move(built));
            joined.children.push_back(value(operands[position]));
            built = std::move(joined);
        }
        return built;
    }

    Node isExpression(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.size() < 2)
        {
            return error(node, "неполное `это`");
        }
        Node scrutinee = expression(parts[0]);
        const TypePtr type = scrutinee.type;
        Node built = make(Op::Matches, booleanType(), node);
        built.children.push_back(std::move(scrutinee));
        built.children.push_back(pattern(parts[1], type));
        if (node.hasToken(KwNot))
        {
            return wrap(Op::Not, booleanType(), std::move(built));
        }
        return built;
    }

    std::vector<uint32_t> cleanupTo(const std::optional<std::string>& label, bool function) const
    {
        std::vector<uint32_t> ids;
        for (auto frame = frames.rbegin(); frame != frames.rend(); ++frame)
        {
            ids.insert(ids.end(), frame->cleanups.rbegin(), frame->cleanups.rend());
            if (frame->function || (!function && frame->loop && (!label || label->empty() || frame->label == *label)))
            {
                break;
            }
        }
        return ids;
    }

    Node prefix(const SyntaxNodeView& node)
    {
        const SyntaxNodeView operand = node.child(0);
        if (node.hasToken(KwTry))
        {
            Node attempted = value(operand);
            Node built = wrap(Op::Try, typeOf(node), std::move(attempted));
            built.offset = node.offset();
            built.cleanup = cleanupTo(std::nullopt, true);
            wrapFailure(built);
            return built;
        }
        if (node.hasToken(KwUnsafe))
        {
            Node inner = expression(operand);
            const TypePtr type = inner.type;
            return wrap(Op::Unsafe, type, std::move(inner));
        }
        if (node.hasToken(KwComptime))
        {
            const TypePtr settled = settledLiteral(typeOf(node));
            if (const std::optional<ConstantValue> value = evaluated(operand))
            {
                return materialize(*value, settled, node.offset(), typer);
            }
            Node inner = expression(operand);
            const TypePtr type = inner.type;
            return wrap(Op::Comptime, type, std::move(inner));
        }
        if (node.hasToken(Minus))
        {
            Node inner = value(operand);
            const TypePtr type = typeOf(node);
            if (const CallFact* fact = operatorAt(node))
            {
                return operatorCall(*fact, std::move(inner), {}, node);
            }
            if (literalKind(inner.type) && !literalKind(type))
            {
                retype(inner, type);
            }
            const TypePtr negated = inner.type;
            Node built = wrap(Op::Negate, negated, std::move(inner));
            built.offset = node.offset();
            return built;
        }
        if (node.hasToken(Star))
        {
            Node inner = expression(operand);
            const TypePtr type = typeOf(node);
            return wrap(Op::Deref, type, std::move(inner));
        }
        if (node.hasToken(KwBitNot))
        {
            Node inner = value(operand);
            const TypePtr type = inner.type;
            return wrap(Op::BitNot, type, std::move(inner));
        }
        return error(node, "неподдержанный префикс");
    }

    void wrapFailure(Node& attempt)
    {
        const TypePtr source = attempt.children.front().type;
        const TypePtr target = current->result;
        if (!source || !target || source->kind != TypeKind::Named || target->kind != TypeKind::Named
            || source->arguments.size() < 2 || target->arguments.size() < 2)
        {
            return;
        }
        const TypePtr failure = source->arguments[1];
        const TypePtr wrapped = target->arguments[1];
        if (sameType(failure, wrapped) || failure->kind == TypeKind::Never || wrapped->kind != TypeKind::Named
            || wrapped->decl->kind != DeclKind::Enum)
        {
            return;
        }
        const std::vector<std::vector<TypePtr>> payloads = typer.variants(wrapped);
        for (size_t index = 0; index < payloads.size() && index < wrapped->decl->variants.size(); ++index)
        {
            if (payloads[index].size() == 1 && sameType(payloads[index].front(), failure))
            {
                attempt.wrapper = static_cast<uint32_t>(index);
                attempt.text = "обернуть " + wrapped->decl->variants[index].display;
                return;
            }
        }
    }

    Node reference(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.empty())
        {
            return error(node, "пустая ссылка");
        }
        Node target = expression(parts.back());
        const bool mutableAccess = node.hasToken(KwMut);
        if (target.op == Op::Slice)
        {
            return target;
        }
        const TypePtr type = referenceTo(target.type, mutableAccess);
        return wrap(Op::Borrow, type, std::move(target), mutableAccess ? "изм" : "");
    }

    Node toSize(Node node) const
    {
        node = deref(std::move(node));
        retype(node, sizeType());
        if (node.type && !sameType(node.type, sizeType()))
        {
            Node failed = convert(std::move(node), unknownType(), Conversion::Rejected, "индекс не `разм`");
            failed.op = Op::Error;
            return failed;
        }
        return node;
    }

    Node index(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.size() < 2)
        {
            return error(node, "неполный индекс");
        }
        Node base = deref(expression(parts[0]));
        const TypePtr type = base.type;
        const bool sequence = type && (type->kind == TypeKind::Slice || type->kind == TypeKind::Array);
        if (sequence && parts[1].kind() == RangeExpr)
        {
            Node built = make(Op::Slice, typeOf(node), node);
            built.children.push_back(std::move(base));
            built.inclusive = parts[1].hasToken(DotDotEq);
            const std::vector<SyntaxNodeView> bounds = parts[1].nodes();
            bool afterDots = false;
            parts[1].forEachChild([&](const SyntaxNodeView&, const std::optional<SyntaxToken>& token)
            {
                if (token)
                {
                    afterDots = true;
                }
                else
                {
                    (afterDots ? built.upperBound : built.lowerBound) = true;
                }
            });
            for (const SyntaxNodeView& bound : bounds)
            {
                built.children.push_back(toSize(expression(bound)));
            }
            return built;
        }
        if (sequence)
        {
            Node position = toSize(expression(parts[1]));
            Node built = make(Op::Element, type->inner, node);
            built.children.push_back(std::move(base));
            built.children.push_back(std::move(position));
            return built;
        }
        if (const CallFact* fact = callAt(node))
        {
            std::vector<Node> rest;
            rest.push_back(expression(parts[1]));
            return deref(operatorCall(*fact, std::move(base), std::move(rest), node));
        }
        return error(node, "индекс не разрешён");
    }

    Node compound(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const TypePtr type = typeOf(node);
        const std::vector<SyntaxNodeView> elements(parts.begin() + (parts.empty() ? 0 : 1), parts.end());
        if (type->kind == TypeKind::Array || type->kind == TypeKind::Vector)
        {
            Node built = make(type->kind == TypeKind::Array ? Op::Array : Op::Vector, type, node);
            for (const SyntaxNodeView& element : elements)
            {
                for (const SyntaxNodeView& item : element.nodes())
                {
                    built.children.push_back(coerce(expression(item), type->inner));
                }
            }
            return built;
        }
        if (type->kind != TypeKind::Named || type->decl->kind != DeclKind::Struct)
        {
            return error(node, "литерал неизвестного типа");
        }
        Node built = make(Op::Struct, type, node);
        const std::vector<TypePtr> fields = typer.fields(type);
        std::vector<bool> given(fields.size());
        size_t positional = 0;
        for (const SyntaxNodeView& element : elements)
        {
            const std::vector<SyntaxNodeView> values = element.nodes();
            if (element.kind() != LiteralElement || values.empty())
            {
                continue;
            }
            const std::optional<SyntaxToken> label = element.token(Identifier);
            const std::optional<SyntaxToken> shorthand =
                !label && values.front().kind() == NameExpr ? values.front().token(Identifier) : std::nullopt;
            std::optional<size_t> target;
            if (label || shorthand)
            {
                target = fieldPosition(type, nameKey((label ? label : shorthand)->text));
            }
            if (!target)
            {
                while (positional < fields.size() && given[positional])
                {
                    ++positional;
                }
                if (positional < fields.size())
                {
                    target = positional;
                }
            }
            if (!target)
            {
                built.children.push_back(error(element, "лишнее значение"));
                continue;
            }
            given[*target] = true;
            Node item = coerce(expression(values.front()), fields[*target]);
            const TypePtr itemType = item.type;
            Node field = wrap(Op::Label, itemType, std::move(item), type->decl->fields[*target].display);
            field.index = static_cast<uint32_t>(*target);
            built.children.push_back(std::move(field));
        }
        return built;
    }

    Node match(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const TypePtr type = typeOf(node);
        Node built = make(Op::Match, type, node);
        if (facts.partialMatches.contains(nodeKey(node)))
        {
            built.incomplete = true;
        }
        TypePtr scrutinee = unknownType();
        for (const SyntaxNodeView& part : parts)
        {
            if (part.kind() != MatchArm)
            {
                Node subject = expression(part);
                scrutinee = subject.type;
                built.children.push_back(std::move(subject));
                continue;
            }
            const std::vector<SyntaxNodeView> arm = part.nodes();
            if (arm.empty())
            {
                continue;
            }
            Node branch = make(Op::Arm, type, part);
            branch.children.push_back(pattern(arm.front(), scrutinee));
            for (size_t position = 1; position < arm.size(); ++position)
            {
                const SyntaxNodeView& piece = arm[position];
                const bool last = position + 1 == arm.size();
                if (!last)
                {
                    branch.guarded = true;
                    branch.children.push_back(value(piece));
                }
                else if (piece.kind() == ExprStmt && !piece.nodes().empty())
                {
                    Node body = expression(piece.child(0));
                    branch.children.push_back(
                        type->kind == TypeKind::Void ? std::move(body) : coerce(std::move(body), type));
                }
                else if (piece.kind() == Block || isStatement(piece))
                {
                    branch.children.push_back(statementBody(piece));
                }
                else
                {
                    Node body = expression(piece);
                    branch.children.push_back(
                        type->kind == TypeKind::Void ? std::move(body) : coerce(std::move(body), type));
                }
            }
            built.children.push_back(std::move(branch));
        }
        return built;
    }

    static bool isStatement(const SyntaxNodeView& node)
    {
        switch (node.kind())
        {
        case BindingStmt:
        case AssignStmt:
        case ExprStmt:
        case ReturnStmt:
        case BreakStmt:
        case ContinueStmt:
        case SpawnStmt:
        case DiscardStmt:
        case IfStmt:
        case LoopStmt:
        case RegionStmt:
        case ThroughStmt:
        case TogetherStmt:
        case UnsafeStmt:
        case DeferStmt:
            return true;
        default:
            return false;
        }
    }

    Node statementBody(const SyntaxNodeView& node)
    {
        if (node.kind() == Block)
        {
            return block(node);
        }
        frames.push_back(Frame{});
        Node built = make(Op::Block, voidType(), node);
        built.children.push_back(statement(node));
        built.cleanup.assign(frames.back().cleanups.rbegin(), frames.back().cleanups.rend());
        frames.pop_back();
        return built;
    }

    Node closure(const SyntaxNodeView& node)
    {
        const TypePtr type = typeOf(node);
        const TypePtr function = stripReferences(type);
        Node built = make(Op::Closure, type, node);
        const bool copy = node.hasToken(LBracket);
        const uint32_t boundary = static_cast<uint32_t>(current->locals.size());
        boundaries.push_back(boundary);
        captures.emplace_back();
        frames.push_back(Frame{true, false, {}, {}});
        const TypePtr savedResult = current->result;
        current->result = function && function->kind == TypeKind::Function ? function->inner : unknownType();
        bool afterFatArrow = false;
        size_t position = 0;
        SyntaxNodeView body;
        node.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterFatArrow = afterFatArrow || token->kind == FatArrow;
                return;
            }
            if (child.kind() == FunctionParam)
            {
                Node parameter = make(Op::PatternBind, unknownType(), child);
                if (const std::optional<SyntaxToken> name = child.token(Identifier); name && child.hasToken(Colon))
                {
                    parameter.index = declare(*name, false);
                    parameter.text = current->locals[parameter.index].name;
                    parameter.type = current->locals[parameter.index].type;
                }
                else if (function && function->kind == TypeKind::Function && position < function->arguments.size())
                {
                    parameter.type = function->arguments[position];
                    parameter.index = addLocal("_", parameter.type, false);
                }
                ++position;
                built.children.push_back(std::move(parameter));
                return;
            }
            if (child.kind() == Block || afterFatArrow)
            {
                body = child;
            }
        });
        if (body && body.kind() == Block)
        {
            built.children.push_back(block(body));
        }
        else if (body)
        {
            Node returned = make(Op::Return, builtinType("никогда"), body);
            returned.children.push_back(coerce(expression(body), current->result));
            returned.cleanup = cleanupTo(std::nullopt, true);
            Node wrapped = make(Op::Block, voidType(), body);
            wrapped.children.push_back(std::move(returned));
            built.children.push_back(std::move(wrapped));
        }
        else
        {
            built.children.push_back(error(node, "замыкание без тела"));
        }
        current->result = savedResult;
        frames.pop_back();
        const std::vector<uint32_t> captured = captures.back();
        captures.pop_back();
        boundaries.pop_back();
        built.captures = captured;
        built.copiesCaptures = copy;
        return built;
    }

    Node range(const SyntaxNodeView& node)
    {
        const TypePtr type = typeOf(node);
        const TypePtr element =
            type->kind == TypeKind::Named && !type->arguments.empty() ? type->arguments.front() : sizeType();
        Node built = make(Op::Range, type, node);
        built.inclusive = node.hasToken(DotDotEq);
        for (const SyntaxNodeView& bound : node.nodes())
        {
            Node item = value(bound);
            retype(item, element);
            built.children.push_back(std::move(item));
        }
        return built;
    }

    Node together(const SyntaxNodeView& node)
    {
        const bool racing = node.token(Identifier).has_value();
        Node built = make(racing ? Op::Race : Op::Join, typeOf(node), node);
        if (const SyntaxNodeView list = node.node(ArgList))
        {
            for (const SyntaxNodeView& branch : list.nodes())
            {
                built.children.push_back(expression(branch));
            }
        }
        return built;
    }

    Node pattern(const SyntaxNodeView& node, const TypePtr& scrutinee)
    {
        TypePtr type = scrutinee;
        if (const auto found = facts.patterns.find(nodeKey(node)); found != facts.patterns.end())
        {
            type = found->second;
        }
        const TypePtr stripped = stripReferences(type);
        switch (node.kind())
        {
        case WildcardPattern:
        case Placeholder:
            return make(Op::PatternAny, type, node);
        case BindingPattern:
            return bindingPattern(node.token(Identifier), node.hasToken(KwMut), node);
        case LiteralPattern:
        {
            std::string text;
            for (const SyntaxToken& token : node.tokens())
            {
                text += std::string(token.text);
            }
            Node built = make(Op::PatternLiteral, stripped, node, text);
            const std::vector<SyntaxToken> tokens = node.tokens();
            size_t position = 0;
            built.literal = patternScalar(tokens, position);
            if (position < tokens.size() && (tokens[position].kind == DotDot || tokens[position].kind == DotDotEq))
            {
                built.inclusive = tokens[position++].kind == DotDotEq;
                built.upper = patternScalar(tokens, position);
            }
            return built;
        }
        case TuplePattern:
        {
            const std::vector<SyntaxNodeView> elements = node.nodes();
            if (!node.hasToken(Comma))
            {
                return elements.empty() ? make(Op::PatternAny, stripped, node) : pattern(elements.front(), type);
            }
            Node built = make(Op::PatternTuple, stripped, node);
            for (size_t position = 0; position < elements.size(); ++position)
            {
                const bool known =
                    stripped && stripped->kind == TypeKind::Tuple && position < stripped->arguments.size();
                built.children.push_back(
                    pattern(elements[position], known ? stripped->arguments[position] : unknownType()));
            }
            return built;
        }
        case OrPattern:
        {
            Node built = make(Op::PatternOr, type, node);
            for (const SyntaxNodeView& alternative : node.nodes())
            {
                built.children.push_back(pattern(alternative, type));
            }
            return built;
        }
        case PathPattern:
            return pathPattern(node, type);
        default:
            return error(node, "неподдержанный образец");
        }
    }

    Node bindingPattern(const std::optional<SyntaxToken>& name, bool mutableBinding, const SyntaxNodeView& node)
    {
        if (!name)
        {
            return error(node, "образец без имени");
        }
        const uint32_t id = declare(*name, mutableBinding);
        Node built = make(Op::PatternBind, current->locals[id].type, node, current->locals[id].name);
        built.index = id;
        return built;
    }

    Node pathPattern(const SyntaxNodeView& node, const TypePtr& type)
    {
        std::vector<SyntaxToken> path;
        for (const SyntaxToken& token : node.tokens())
        {
            if (token.kind == Identifier)
            {
                path.push_back(token);
            }
        }
        if (path.empty())
        {
            return error(node, "пустой образец");
        }
        const SyntaxNodeView list = node.node(PatternArgList);
        const SyntaxNodeView fields = node.node(PatternFieldList);
        if (path.size() == 1 && !list && !fields && !startsUppercase(path.front().text))
        {
            return bindingPattern(path.front(), false, node);
        }
        const TypePtr stripped = stripReferences(type);
        const std::string key = nameKey(path.back().text);
        if (stripped && stripped->kind == TypeKind::Named && stripped->decl->kind == DeclKind::Struct)
        {
            return structPattern(fields, stripped, node);
        }
        if (const std::optional<size_t> found = variantIndex(stripped, key))
        {
            Node built = make(Op::PatternVariant, stripped, node, variantDisplay(stripped, *found));
            built.index = static_cast<uint32_t>(*found);
            const std::vector<TypePtr> payload = payloadTypes(stripped, *found);
            if (list)
            {
                size_t position = 0;
                for (const SyntaxNodeView& argument : list.nodes())
                {
                    const TypePtr element = position < payload.size() ? payload[position] : unknownType();
                    const std::vector<SyntaxNodeView> inner = argument.nodes();
                    built.children.push_back(
                        inner.empty() ? make(Op::PatternAny, element, argument) : pattern(inner.front(), element));
                    ++position;
                }
            }
            if (fields)
            {
                variantFields(fields, stripped, *found, payload, built);
            }
            return built;
        }
        return constantPattern(node, path, stripped);
    }

    void variantFields(const SyntaxNodeView& fields, const TypePtr& type, size_t variantNumber,
        const std::vector<TypePtr>& payload, Node& built)
    {
        if (type->kind != TypeKind::Named)
        {
            return;
        }
        const std::vector<std::string>& labels = type->decl->variants[variantNumber].labels;
        for (const SyntaxNodeView& field : fields.nodes())
        {
            const std::optional<SyntaxToken> name = field.token(Identifier);
            if (!name)
            {
                continue;
            }
            const auto found = std::find(labels.begin(), labels.end(), nameKey(name->text));
            const size_t position = static_cast<size_t>(found - labels.begin());
            const TypePtr element = position < payload.size() ? payload[position] : unknownType();
            const std::vector<SyntaxNodeView> inner = field.nodes();
            Node part = inner.empty() ? bindingPattern(name, false, field) : pattern(inner.front(), element);
            const TypePtr partType = part.type;
            Node tagged = wrap(Op::Label, partType, std::move(part), normalizedName(name->text));
            tagged.index = static_cast<uint32_t>(position);
            built.children.push_back(std::move(tagged));
        }
    }

    Node structPattern(const SyntaxNodeView& fields, const TypePtr& type, const SyntaxNodeView& node)
    {
        Node built = make(Op::PatternStruct, type, node);
        if (!fields)
        {
            return built;
        }
        const std::vector<TypePtr> types = typer.fields(type);
        for (const SyntaxNodeView& field : fields.nodes())
        {
            const std::optional<SyntaxToken> name = field.token(Identifier);
            const std::optional<size_t> position = name ? fieldPosition(type, nameKey(name->text)) : std::nullopt;
            if (!position)
            {
                built.children.push_back(error(field, "нет поля в образце"));
                continue;
            }
            const std::vector<SyntaxNodeView> inner = field.nodes();
            Node part = inner.empty() ? bindingPattern(name, false, field) : pattern(inner.front(), types[*position]);
            const TypePtr partType = part.type;
            Node tagged = wrap(Op::Label, partType, std::move(part), normalizedName(name->text));
            tagged.index = static_cast<uint32_t>(*position);
            built.children.push_back(std::move(tagged));
        }
        return built;
    }

    Node constantPattern(const SyntaxNodeView& node, const std::vector<SyntaxToken>& path, const TypePtr& type)
    {
        SourceModule* owner = module;
        for (size_t position = 0; position + 1 < path.size(); ++position)
        {
            const Entry* entry = declarations.lookup(owner, nameKey(path[position].text));
            if (entry == nullptr || entry->kind != EntryKind::Module || entry->target == nullptr)
            {
                return error(node, "неизвестный образец");
            }
            owner = entry->target;
        }
        const Entry* entry = declarations.lookup(owner, nameKey(path.back().text));
        if (entry == nullptr || entry->kind != EntryKind::Const)
        {
            return error(node, "неизвестный образец");
        }
        const std::string name = enqueueConstant(*owner, entry->constant, nameKey(path.back().text));
        return make(Op::PatternConstant, type, node, name);
    }

    Node block(const SyntaxNodeView& node)
    {
        frames.push_back(Frame{});
        return finishBlock(node);
    }

    Node finishBlock(const SyntaxNodeView& node)
    {
        Node built = make(Op::Block, voidType(), node);
        for (const SyntaxNodeView& part : node.nodes())
        {
            built.children.push_back(statement(part));
        }
        const bool leaves = !built.children.empty() && built.children.back().type
            && built.children.back().type->kind == TypeKind::Never;
        if (!leaves)
        {
            built.cleanup.assign(frames.back().cleanups.rbegin(), frames.back().cleanups.rend());
        }
        frames.pop_back();
        return built;
    }

    uint32_t addCleanup(CleanupKind kind, Node body)
    {
        current->cleanups.push_back(Cleanup{kind, std::move(body)});
        const uint32_t id = static_cast<uint32_t>(current->cleanups.size() - 1);
        frames.back().cleanups.push_back(id);
        return id;
    }

    Node statement(const SyntaxNodeView& node)
    {
        switch (node.kind())
        {
        case BindingStmt:
            return binding(node);
        case AssignStmt:
            return assignment(node);
        case ExprStmt:
        case DiscardStmt:
        {
            const bool discard = node.kind() == DiscardStmt;
            const std::vector<SyntaxNodeView> parts = node.nodes();
            if (parts.empty())
            {
                return error(node, "пустая инструкция");
            }
            Node built = make(discard ? Op::Discard : Op::Evaluate, voidType(), node);
            built.children.push_back(expression(parts.front()));
            return built;
        }
        case ReturnStmt:
        {
            Node built = make(Op::Return, builtinType("никогда"), node);
            if (!node.nodes().empty())
            {
                built.children.push_back(coerce(expression(node.child(0)), current->result));
            }
            built.cleanup = cleanupTo(std::nullopt, true);
            return built;
        }
        case BreakStmt:
        case ContinueStmt:
        {
            const std::optional<SyntaxToken> label = node.token(Identifier);
            const std::string name = label ? normalizedName(label->text) : std::string();
            Node built = make(node.kind() == BreakStmt ? Op::Break : Op::Continue, builtinType("никогда"), node, name);
            built.cleanup = cleanupTo(name, false);
            return built;
        }
        case IfStmt:
            return conditional(node);
        case LoopStmt:
            return loop(node);
        case RegionStmt:
        case ThroughStmt:
            return region(node);
        case UnsafeStmt:
        case TogetherStmt:
        {
            Node built = make(node.kind() == UnsafeStmt ? Op::Unsafe : Op::Scope, voidType(), node);
            for (const SyntaxNodeView& part : node.nodes())
            {
                built.children.push_back(part.kind() == Block ? block(part) : expression(part));
            }
            return built;
        }
        case DeferStmt:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            if (parts.empty())
            {
                return error(node, "пустое `отложить`");
            }
            Node body = parts.front().kind() == Block || isStatement(parts.front()) ? statementBody(parts.front())
                                                                                    : expression(parts.front());
            const uint32_t id = addCleanup(CleanupKind::Deferred, std::move(body));
            Node built = make(Op::Defer, voidType(), node);
            built.index = id;
            return built;
        }
        case SpawnStmt:
        {
            Node built = make(Op::Spawn, voidType(), node);
            for (const SyntaxNodeView& part : node.nodes())
            {
                built.children.push_back(expression(part));
            }
            return built;
        }
        case Block:
            return block(node);
        default:
            return error(node, "неподдержанная инструкция");
        }
    }

    Node binding(const SyntaxNodeView& node)
    {
        const std::optional<SyntaxToken> name = node.token(Identifier);
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const size_t valueIndex = node.hasToken(Colon) ? 1 : 0;
        std::optional<Node> initial;
        if (valueIndex < parts.size())
        {
            initial = expression(parts[valueIndex]);
        }
        if (!name)
        {
            return error(node, "привязка без имени");
        }
        Node built = make(Op::Let, voidType(), node);
        built.index = declare(*name, node.hasToken(KwMut));
        built.text = current->locals[built.index].name;
        if (initial)
        {
            built.children.push_back(coerce(std::move(*initial), current->locals[built.index].type));
        }
        return built;
    }

    Node assignment(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const std::vector<SyntaxToken> operators = node.tokens();
        if (parts.size() < 2 || operators.empty())
        {
            return error(node, "неполное присваивание");
        }
        const SyntaxNodeView target = parts.front();
        const bool plain = operators.front().kind == Eq;
        if (target.kind() == NameExpr && target.token(Identifier) && !nameAt(target))
        {
            Node initial = expression(parts[1]);
            Node built = make(Op::Let, voidType(), node);
            built.index = declare(*target.token(Identifier), node.hasToken(KwMut));
            built.text = current->locals[built.index].name;
            built.children.push_back(coerce(std::move(initial), current->locals[built.index].type));
            return built;
        }
        if (plain && (target.kind() == TupleExpr || target.kind() == CallExpr || target.kind() == CompoundLiteral))
        {
            Node source = expression(parts[1]);
            const TypePtr type = source.type;
            Node built = make(Op::Destructure, voidType(), node);
            built.children.push_back(std::move(source));
            built.children.push_back(destructure(target, type));
            return built;
        }
        if (target.kind() == Placeholder)
        {
            Node built = make(Op::Discard, voidType(), node);
            built.children.push_back(expression(parts[1]));
            return built;
        }
        Node place = expression(target);
        if (place.type && place.type->kind == TypeKind::Reference)
        {
            const TypePtr inner = place.type->inner;
            const bool reassigns = plain && typeOf(parts[1])->kind == TypeKind::Reference;
            if (!reassigns)
            {
                place = wrap(Op::Deref, inner, std::move(place));
            }
        }
        Node source = expression(parts[1]);
        if (!plain)
        {
            if (const CallFact* fact = operatorAt(parts[1]))
            {
                std::vector<Node> rest;
                rest.push_back(std::move(source));
                Node built = make(Op::Assign, voidType(), node);
                Node copy = place;
                built.children.push_back(std::move(place));
                built.children.push_back(operatorCall(*fact, std::move(copy), std::move(rest), node));
                return built;
            }
            source = deref(std::move(source));
            if (place.type && place.type->kind == TypeKind::Vector)
            {
                retype(source, place.type->inner);
            }
            else
            {
                retype(source, place.type);
            }
            Node built = make(Op::CompoundAssign, voidType(), node);
            built.offset = operators.front().offset;
            built.operation = operatorOf(compoundOperation(operators.front().kind).value_or(operators.front().kind));
            built.children.push_back(std::move(place));
            built.children.push_back(std::move(source));
            return built;
        }
        Node built = make(Op::Assign, voidType(), node);
        const TypePtr type = place.type;
        built.children.push_back(std::move(place));
        built.children.push_back(coerce(std::move(source), type));
        return built;
    }

    Node destructure(const SyntaxNodeView& target, const TypePtr& source)
    {
        TypePtr type = source;
        if (const auto found = facts.patterns.find(nodeKey(target)); found != facts.patterns.end())
        {
            type = found->second;
        }
        const TypePtr stripped = stripReferences(type);
        switch (target.kind())
        {
        case NameExpr:
        {
            const std::optional<SyntaxToken> name = target.token(Identifier);
            if (nameAt(target))
            {
                return expression(target);
            }
            return bindingPattern(name, false, target);
        }
        case Placeholder:
            return make(Op::PatternAny, type, target);
        case TupleExpr:
        {
            Node built = make(Op::PatternTuple, stripped, target);
            const std::vector<SyntaxNodeView> elements = target.nodes();
            for (size_t position = 0; position < elements.size(); ++position)
            {
                const bool known =
                    stripped && stripped->kind == TypeKind::Tuple && position < stripped->arguments.size();
                built.children.push_back(
                    destructure(elements[position], known ? stripped->arguments[position] : unknownType()));
            }
            return built;
        }
        case CallExpr:
        {
            const SyntaxNodeView callee = target.child(0);
            const std::optional<SyntaxToken> name = callee.token(Identifier);
            const std::optional<size_t> found = name ? variantIndex(stripped, nameKey(name->text)) : std::nullopt;
            if (!found)
            {
                return error(target, "неизвестный вариант в образце");
            }
            Node built = make(Op::PatternVariant, stripped, target, variantDisplay(stripped, *found));
            built.index = static_cast<uint32_t>(*found);
            const std::vector<TypePtr> payload = payloadTypes(stripped, *found);
            const SyntaxNodeView list = target.node(ArgList);
            const std::vector<SyntaxNodeView> values = list ? list.nodes() : std::vector<SyntaxNodeView>();
            for (size_t position = 0; position < values.size(); ++position)
            {
                built.children.push_back(
                    destructure(values[position], position < payload.size() ? payload[position] : unknownType()));
            }
            return built;
        }
        case CompoundLiteral:
        {
            if (!stripped || stripped->kind != TypeKind::Named)
            {
                return error(target, "образец не структуры");
            }
            Node built = make(Op::PatternStruct, stripped, target);
            const std::vector<TypePtr> fields = typer.fields(stripped);
            for (const SyntaxNodeView& element : target.nodes())
            {
                if (element.kind() != LiteralElement)
                {
                    continue;
                }
                const std::vector<SyntaxNodeView> values = element.nodes();
                const std::optional<SyntaxToken> label = element.token(Identifier);
                const std::optional<SyntaxToken> field =
                    label ? label : (values.empty() ? std::nullopt : values.front().token(Identifier));
                const std::optional<size_t> position =
                    field ? fieldPosition(stripped, nameKey(field->text)) : std::nullopt;
                if (!position || values.empty())
                {
                    continue;
                }
                Node part = destructure(values.front(), fields[*position]);
                const TypePtr partType = part.type;
                Node tagged = wrap(Op::Label, partType, std::move(part), normalizedName(field->text));
                tagged.index = static_cast<uint32_t>(*position);
                built.children.push_back(std::move(tagged));
            }
            return built;
        }
        default:
            return error(target, "неподдержанный образец присваивания");
        }
    }

    Node conditional(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.size() < 2)
        {
            return error(node, "неполное `если`");
        }
        if (const auto decided = facts.decisions.find(nodeKey(node)); decided != facts.decisions.end())
        {
            const size_t chosen = decided->second ? 1 : 2;
            if (chosen >= parts.size())
            {
                return make(Op::Block, voidType(), node);
            }
            return parts[chosen].kind() == IfStmt ? conditional(parts[chosen]) : block(parts[chosen]);
        }
        if (node.hasToken(KwComptime))
        {
            return error(node, "нерешённый `компил если`");
        }
        frames.push_back(Frame{});
        Node built = make(Op::If, voidType(), node);
        built.children.push_back(value(parts[0]));
        built.children.push_back(block(parts[1]));
        if (parts.size() > 2)
        {
            built.children.push_back(parts[2].kind() == IfStmt ? conditional(parts[2]) : block(parts[2]));
        }
        frames.pop_back();
        return built;
    }

    Node loop(const SyntaxNodeView& node)
    {
        if (node.hasToken(KwComptime))
        {
            return error(node, "`цикл компил` не развёрнут");
        }
        const std::optional<SyntaxToken> label = node.hasToken(Colon) ? node.token(Identifier) : std::nullopt;
        const std::string name = label ? normalizedName(label->text) : std::string();
        SyntaxNodeView patternNode;
        SyntaxNodeView source;
        SyntaxNodeView condition;
        SyntaxNodeView body;
        bool afterIn = false;
        node.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterIn = afterIn || token->kind == KwIn;
                return;
            }
            if (child.kind() == Block)
            {
                body = child;
            }
            else if (node.hasToken(KwIn) && !afterIn)
            {
                patternNode = child;
            }
            else if (afterIn)
            {
                source = child;
            }
            else
            {
                condition = child;
            }
        });
        if (!body)
        {
            return error(node, "цикл без тела");
        }
        if (!source)
        {
            Node built = make(Op::While, voidType(), node, name);
            Node always = make(Op::Literal, booleanType(), node, "да");
            always.literal = Scalar{true};
            built.children.push_back(condition ? value(condition) : std::move(always));
            frames.push_back(Frame{false, true, name, {}});
            built.children.push_back(finishBlock(body));
            return built;
        }
        return iteration(node, name, patternNode, source, body);
    }

    Node iteration(const SyntaxNodeView& node, const std::string& label, const SyntaxNodeView& patternNode,
        const SyntaxNodeView& source, const SyntaxNodeView& body)
    {
        const bool mutableBinding = node.hasToken(KwMut);
        Node sequence = expression(source);
        TypePtr type = stripReferences(sequence.type);
        const auto calls = facts.iterations.find(nodeKey(source));
        Node built = make(Op::ForEach, voidType(), node, label);
        if (calls != facts.iterations.end())
        {
            built.op = Op::ForNext;
            Node iterator = std::move(sequence);
            for (size_t position = 0; position + 1 < calls->second.size(); ++position)
            {
                iterator = operatorCall(calls->second[position], std::move(iterator), {}, source);
            }
            const CallFact& next = calls->second.back();
            const uint32_t state = addLocal("итератор", iterator.type, true);
            Node initial = make(Op::Let, voidType(), source, "итератор");
            initial.index = state;
            initial.children.push_back(std::move(iterator));
            built.children.push_back(std::move(initial));
            built.children.push_back(operatorCall(next, localNode(state, source), {}, source));
            type = next.result && next.result->kind == TypeKind::Optional ? next.result->inner : unknownType();
        }
        else if (type && type->kind == TypeKind::Named && type->decl->key == RANGE_TYPE)
        {
            built.op = Op::ForRange;
            built.children.push_back(deref(std::move(sequence)));
            type = type->arguments.empty() ? unknownType() : type->arguments.front();
        }
        else if (type && (type->kind == TypeKind::Slice || type->kind == TypeKind::Array))
        {
            built.children.push_back(deref(std::move(sequence)));
            type = referenceTo(type->inner, mutableBinding);
        }
        else
        {
            return error(node, "источник не обходится");
        }
        frames.push_back(Frame{false, true, label, {}});
        if (patternNode)
        {
            built.children.push_back(pattern(patternNode, type));
        }
        built.children.push_back(finishBlock(body));
        return built;
    }

    Node region(const SyntaxNodeView& node)
    {
        const bool through = node.kind() == ThroughStmt;
        Node built = make(through ? Op::Through : Op::Region, voidType(), node);
        SyntaxNodeView body;
        for (const SyntaxNodeView& part : node.nodes())
        {
            if (part.kind() == Block)
            {
                body = part;
            }
            else
            {
                built.children.push_back(expression(part));
            }
        }
        frames.push_back(Frame{});
        if (!through)
        {
            addCleanup(CleanupKind::EndRegion, make(Op::Region, voidType(), node));
        }
        if (body)
        {
            built.children.push_back(finishBlock(body));
        }
        else
        {
            frames.pop_back();
        }
        return built;
    }

    void collectType(const TypePtr& type, std::set<std::string>& seen, std::deque<TypePtr>& queue)
    {
        if (!type)
        {
            return;
        }
        if (type->inner)
        {
            collectType(type->inner, seen, queue);
        }
        for (const TypePtr& argument : type->arguments)
        {
            collectType(argument, seen, queue);
        }
        if (type->kind == TypeKind::Named && type->decl->kind != DeclKind::Trait && type->builtin.empty()
            && isKnown(type) && seen.insert(typeName(type)).second)
        {
            queue.push_back(type);
        }
    }

    void collectNode(const Node& node, std::set<std::string>& seen, std::deque<TypePtr>& queue)
    {
        collectType(node.type, seen, queue);
        for (const Node& child : node.children)
        {
            collectNode(child, seen, queue);
        }
    }

    void collectTypes()
    {
        std::set<std::string> seen;
        std::deque<TypePtr> queue;
        for (const Function& function : result.functions)
        {
            collectType(function.result, seen, queue);
            for (const Local& local : function.locals)
            {
                collectType(local.type, seen, queue);
            }
            collectNode(function.body, seen, queue);
            for (const Cleanup& cleanup : function.cleanups)
            {
                collectNode(cleanup.body, seen, queue);
            }
        }
        for (const Constant& constant : result.constants)
        {
            collectType(constant.type, seen, queue);
            collectNode(constant.value, seen, queue);
        }
        std::vector<std::pair<TypeEntry, RecordShape>> entries;
        while (!queue.empty())
        {
            const TypePtr type = queue.front();
            queue.pop_front();
            TypeEntry entry;
            entry.name = typeName(type);
            entry.enumeration = type->decl->kind == DeclKind::Enum;
            entry.columns = type->decl->node.hasToken(KwSet);
            if (entry.enumeration)
            {
                const std::vector<std::vector<TypePtr>> payloads = typer.variants(type);
                for (size_t index = 0; index < payloads.size(); ++index)
                {
                    entry.variants.push_back(tp::Variant{type->decl->variants[index].display, payloads[index], {}});
                    for (const TypePtr& payload : payloads[index])
                    {
                        collectType(payload, seen, queue);
                    }
                }
            }
            else
            {
                const std::vector<TypePtr> fields = typer.fields(type);
                for (size_t index = 0; index < fields.size(); ++index)
                {
                    entry.fields.push_back(tp::Field{type->decl->fields[index].display, fields[index], 0});
                    collectType(fields[index], seen, queue);
                }
            }
            entries.emplace_back(std::move(entry), recordShape(type->decl->node));
        }
        std::sort(entries.begin(), entries.end(),
            [](const auto& left, const auto& right) { return left.first.name < right.first.name; });
        std::vector<RecordShape> shapes;
        for (auto& [entry, shape] : entries)
        {
            result.types.push_back(std::move(entry));
            shapes.push_back(std::move(shape));
        }
        placeTypes(result.types, shapes);
    }

    struct Evaluation
    {
        std::unique_ptr<Declarations> declarations;
        std::unique_ptr<ComptimeEvaluator> evaluator;
    };

    ComptimeEvaluator& evaluatorFor(SourceModule& source)
    {
        Evaluation& evaluation = evaluations[&source];
        if (!evaluation.evaluator)
        {
            evaluation.declarations = std::make_unique<Declarations>(*program, source);
            evaluation.evaluator = factory(*program, source, *evaluation.declarations);
        }
        return *evaluation.evaluator;
    }

    std::optional<ConstantValue> evaluated(const SyntaxNodeView& expression)
    {
        const std::vector<std::pair<std::string, TypePtr>> bound(activeBindings.begin(), activeBindings.end());
        return evaluatorFor(*module).valueOf(expression, *module, bound);
    }

    EvaluatorFactory factory;
    std::map<SourceModule*, Evaluation> evaluations;
    Bindings activeBindings;
    std::shared_ptr<splav::Program> program;
    std::shared_ptr<Typer> analysis;
    Typer& typer;
    const Declarations& declarations;
    Program result;
    std::deque<Instance> pending;
    std::map<std::string, tp::ComparisonMethods> comparisons;
    std::map<std::string, std::vector<std::string>> traits;
    std::map<std::string, tp::MethodTable> tables;
    std::set<std::string> comparedTypes;
    std::set<std::string> queued;
    std::deque<ConstantRequest> pendingConstants;
    std::set<std::string> constantNames;
    Facts facts;
    Function* current = nullptr;
    SourceModule* module = nullptr;
    std::map<uint32_t, uint32_t> localIds;
    std::vector<Frame> frames;
    uint32_t selfLocal = NO_LOCAL;
    std::vector<std::vector<uint32_t>> captures;
    std::vector<uint32_t> boundaries;
};

}

Program build(std::shared_ptr<splav::Program> program, SourceModule& entry, const EvaluatorFactory& evaluators)
{
    return Builder(std::move(program), entry, evaluators).build();
}

}
