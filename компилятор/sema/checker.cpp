#include "sema/checker.hpp"
#include "syntax/literals.hpp"

#include "sema/coverage.hpp"
#include "sema/declarations.hpp"
#include "sema/facts.hpp"
#include "sema/literal_fold.hpp"
#include "sema/naming.hpp"
#include "sema/syntax_view.hpp"
#include "sema/types.hpp"
#include "syntax/lexer.hpp"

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

namespace splav
{

using SourceModule = Module;

namespace
{

using enum SyntaxKind;

constexpr std::string_view DYN_MARK = "дин";

struct LocalInfo
{
    TypePtr type;
    uint32_t declared = 0;
    bool mutableBinding = false;
};

struct TypeContext
{
    SourceModule* module = nullptr;
    std::map<std::string, TypePtr> substitution;
    TypePtr selfType;
    std::map<std::string, std::vector<TypePtr>> bounds = {};
};

enum class Denotes
{
    Value,
    Type,
    Module,
    Function,
    Header,
};

struct Denoted
{
    Denotes kind = Denotes::Value;
    TypePtr type;
    SourceModule* module = nullptr;
    const FunctionInfo* function = nullptr;
};

constexpr int INSTANTIATION_LIMIT = 64;

struct Instantiations
{
    std::set<std::string> started;
    int depth = 0;
};

struct LiteralSite
{
    SyntaxNodeView node;
    size_t operands = 0;
};

class Checker
{
public:
    Checker(Program& owner, SourceModule& checked, Language chosen, Instantiations* sharedInstances = nullptr,
        std::shared_ptr<Declarations> existing = nullptr)
        : program(owner), module(checked), language(chosen),
          sharedDeclarations(existing ? std::move(existing) : std::make_shared<Declarations>(owner, checked)),
          declarations(*sharedDeclarations),
          instantiations(sharedInstances != nullptr ? sharedInstances : &ownInstantiations)
    {
    }

    const Declarations& collected() const
    {
        return declarations;
    }

    std::shared_ptr<Declarations> shareDeclarations() const
    {
        return sharedDeclarations;
    }

    Facts record(const FunctionInfo& function, const std::map<std::string, TypePtr>& bindings)
    {
        Facts found;
        captureCheck(function, bindings.empty() ? nullptr : &bindings, &found);
        return found;
    }

    Facts recordConstant(const SyntaxNodeView& constant)
    {
        Facts found;
        std::vector<SyntaxNodeView> parts;
        for (const SyntaxNodeView& child : constant.nodes())
        {
            if (child.kind() != Attribute)
            {
                parts.push_back(child);
            }
        }
        if (parts.empty())
        {
            return found;
        }
        typeContext = TypeContext{&module, {}, nullptr};
        const TypePtr declared =
            constant.hasToken(Colon) && parts.size() >= 2 ? resolveType(parts.front(), typeContext) : nullptr;
        if (!declared && resolveType(parts.back(), typeContext)->kind != TypeKind::Unknown
            && parts.back().kind() != Literal)
        {
            return found;
        }
        facts = &found;
        scopes.assign(1, {});
        const TypePtr value = infer(parts.back(), declared ? declared : unknownType());
        if (declared)
        {
            expectCompatible(value, declared, parts.back(), parts.front());
        }
        found.result = declared ? declared : settled(value);
        facts = nullptr;
        reports.clear();
        reported.clear();
        return found;
    }

    bool satisfies(const TypePtr& type, const TypeDecl* trait) const
    {
        return implements(type, trait);
    }

    std::vector<TypePtr> fieldTypes(const TypePtr& named)
    {
        std::vector<TypePtr> result;
        const TypeContext context = contextFor(named);
        for (const FieldDecl& field : named->decl->fields)
        {
            const TypePtr resolved = resolveType(field.type, context);
            const bool meta =
                resolved->kind == TypeKind::Unknown && field.type.kind() == NameExpr && declaresType(field.type);
            result.push_back(meta ? makeMeta(unknownType()) : resolved);
        }
        return result;
    }

    std::vector<std::vector<TypePtr>> variantTypes(const TypePtr& named)
    {
        std::vector<std::vector<TypePtr>> result;
        for (const VariantDecl& variant : named->decl->variants)
        {
            result.push_back(variantPayload(named, variant.key));
        }
        return result;
    }

    void attach(const EvaluatorFactory& evaluators)
    {
        factory = evaluators;
        if (evaluators)
        {
            evaluator = evaluators(program, module, declarations);
        }
    }

    std::vector<Report> run()
    {
        const SyntaxNodeView root(module.root.get(), 0);
        for (const SyntaxNodeView& item : root.nodes())
        {
            checkItem(item);
        }
        settlePendingLiterals();
        std::stable_sort(reports.begin(), reports.end(),
            [](const Report& left, const Report& right) { return left.offset < right.offset; });
        return std::move(reports);
    }

private:
    std::string say(std::string_view russian, std::string_view english) const
    {
        return std::string(language == Language::Russian ? russian : english);
    }

    std::string show(const TypePtr& type) const
    {
        return typeText(type, &module, declarations.prelude);
    }

    std::string text(const SyntaxNodeView& node) const
    {
        return firstLine(module.source, node.offset(), node.end());
    }

    void report(
        uint16_t code, uint32_t offset, uint32_t length, std::string message, std::vector<ReportNote> notes = {})
    {
        if (!reported.insert({code, offset}).second)
        {
            return;
        }
        reports.push_back(Report{code, offset, length, std::move(message), std::move(notes)});
    }

    void reportNode(uint16_t code, const SyntaxNodeView& node, std::string message, std::vector<ReportNote> notes = {})
    {
        const uint32_t end = node.offset() + static_cast<uint32_t>(text(node).size());
        report(code, node.offset(), end - node.offset(), std::move(message), std::move(notes));
    }

    bool isResultType(const TypePtr& type) const
    {
        return type && type->kind == TypeKind::Named && type->decl->key == RESULT_TYPE
            && type->decl->module == declarations.prelude;
    }

    TypePtr resolveType(const SyntaxNodeView& node, const TypeContext& context)
    {
        if (!node)
        {
            return unknownType();
        }
        switch (node.kind())
        {
        case NameExpr:
        {
            if (node.hasToken(KwSelfType))
            {
                return context.selfType ? context.selfType : unknownType();
            }
            const std::optional<SyntaxToken> name = node.token(Identifier);
            if (!name)
            {
                return unknownType();
            }
            const std::string key = nameKey(name->text);
            if (const auto found = context.substitution.find(key); found != context.substitution.end())
            {
                return found->second;
            }
            if (const Entry* entry = declarations.lookup(context.module, key))
            {
                if (entry->kind == EntryKind::Type)
                {
                    return namedType(entry->type, std::vector<TypePtr>(entry->type->parameters.size(), unknownType()));
                }
                if (entry->kind == EntryKind::Const)
                {
                    return aliasedType(entry->constant, context);
                }
            }
            return builtinType(key);
        }
        case FieldExpr:
            return memberTypeOf(context.module, node);
        case SentinelType:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            auto type = std::make_shared<Type>();
            type->kind = node.hasToken(Star) ? TypeKind::Pointer : TypeKind::Slice;
            type->mutableAccess = node.hasToken(KwMut);
            type->builtin = SENTINEL;
            type->inner = parts.empty() ? unknownType() : resolveType(parts.back(), context);
            return type;
        }
        case CallExpr:
            return resolveGeneric(node, context);
        case RefExpr:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            return referenceTo(
                parts.empty() ? unknownType() : resolveType(parts.back(), context), node.hasToken(KwMut));
        }
        case OptionalType:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            return optionalOf(parts.empty() ? unknownType() : resolveType(parts.back(), context));
        }
        case SliceType:
        case ArrayType:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            auto type = std::make_shared<Type>();
            type->kind = node.kind() == SliceType ? TypeKind::Slice : TypeKind::Array;
            type->mutableAccess = node.hasToken(KwMut);
            type->inner = parts.empty() ? unknownType() : resolveType(parts.back(), context);
            if (node.kind() == ArrayType && parts.size() >= 2)
            {
                type->builtin = lengthText(parts.front(), context);
            }
            return type;
        }
        case PointerType:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            auto type = std::make_shared<Type>();
            type->kind = TypeKind::Pointer;
            type->inner = parts.empty() ? unknownType() : resolveType(parts.back(), context);
            return type;
        }
        case TupleExpr:
        {
            auto type = std::make_shared<Type>();
            type->kind = TypeKind::Tuple;
            for (const SyntaxNodeView& element : node.nodes())
            {
                type->arguments.push_back(resolveType(element, context));
            }
            return type;
        }
        case ParenExpr:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            return parts.empty() ? unknownType() : resolveType(parts.front(), context);
        }
        case FunctionExpr:
            return functionTypeOf(node, context);
        case DynType:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            const TypePtr trait = parts.empty() ? unknownType() : resolveType(parts.back(), context);
            if (!trait || trait->kind != TypeKind::Named || trait->decl->kind != DeclKind::Trait)
            {
                return unknownType();
            }
            auto erased = std::make_shared<Type>(*trait);
            erased->builtin = std::string(DYN_MARK);
            return erased;
        }
        default:
            return unknownType();
        }
    }

    std::string lengthText(const SyntaxNodeView& node, const TypeContext& context)
    {
        SourceModule& owner = context.module != nullptr ? *context.module : module;
        const std::optional<SyntaxToken> token = node.firstToken();
        if (node.kind() == Literal && token && token->kind == Integer)
        {
            if (const std::optional<uint64_t> length = decodeInteger(token->text))
            {
                return std::to_string(*length);
            }
        }
        else if (node.kind() != Placeholder && evaluator)
        {
            const std::optional<ConstantValue> length = evaluator->valueOf(node, owner, {});
            reportExhaustion(node);
            if (length && length->kind == ConstantValue::Kind::Integer && !length->negative)
            {
                return std::to_string(length->magnitude);
            }
        }
        return firstLine(owner.source, node.offset(), node.end());
    }

    static bool typeExpression(const SyntaxNodeView& node)
    {
        switch (node.kind())
        {
        case CallExpr:
        case NameExpr:
        case FieldExpr:
        case OptionalType:
        case PointerType:
        case SliceType:
        case ArrayType:
        case SentinelType:
        case DynType:
            return true;
        case FunctionExpr:
            return !node.node(Block) && !node.hasToken(FatArrow);
        default:
            return false;
        }
    }

    TypePtr functionTypeOf(const SyntaxNodeView& node, const TypeContext& context)
    {
        auto type = std::make_shared<Type>();
        type->kind = TypeKind::Function;
        bool afterArrow = false;
        node.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterArrow = afterArrow || token->kind == Arrow;
                return;
            }
            if (child.kind() == FunctionParam && child.hasToken(Ellipsis))
            {
                type->variadic = true;
            }
            else if (child.kind() == FunctionParam)
            {
                const std::vector<SyntaxNodeView> parts = child.nodes();
                type->arguments.push_back(parts.empty() ? unknownType() : resolveType(parts.back(), context));
            }
            else if (afterArrow && !type->inner)
            {
                type->inner = resolveType(child, context);
            }
        });
        if (!type->inner)
        {
            type->inner = builtinType("пусто");
        }
        return type;
    }

    TypePtr aliasedType(const SyntaxNodeView& constant, const TypeContext& context)
    {
        const std::pair<const SourceModule*, uint32_t> key{context.module, constant.offset()};
        if (constant.hasToken(Colon) || !aliasesInProgress.insert(key).second)
        {
            return unknownType();
        }
        SyntaxNodeView initializer;
        for (const SyntaxNodeView& part : constant.nodes())
        {
            if (part.kind() != Attribute)
            {
                initializer = part;
            }
        }
        const bool typeLike = initializer && typeExpression(initializer);
        const TypePtr type =
            typeLike ? resolveType(initializer, TypeContext{context.module, {}, nullptr}) : unknownType();
        aliasesInProgress.erase(key);
        return type;
    }

    static bool returnsType(const FunctionInfo& function)
    {
        bool afterArrow = false;
        bool result = false;
        function.signature.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterArrow = afterArrow || token->kind == Arrow;
                return;
            }
            if (afterArrow && child.kind() == NameExpr && child.token(Identifier))
            {
                result = nameKey(child.token(Identifier)->text) == "тип";
            }
        });
        return result;
    }

    TypePtr evaluateTypeCall(const FunctionInfo& function, const std::vector<SyntaxNodeView>& argumentNodes,
        const TypeContext& context, const SyntaxNodeView& at)
    {
        if (!evaluator)
        {
            return unknownType();
        }
        std::vector<TypePtr> arguments;
        for (const SyntaxNodeView& argument : argumentNodes)
        {
            TypePtr type = resolveType(argument, context);
            if (!isKnown(type))
            {
                return unknownType();
            }
            arguments.push_back(std::move(type));
        }
        TypePtr type = evaluator->evaluateType(function, arguments);
        reportExhaustion(at);
        return type;
    }

    void reportExhaustion(const SyntaxNodeView& at)
    {
        if (!evaluator)
        {
            return;
        }
        const std::optional<ComptimeExhaustion> exhaustion = evaluator->takeExhaustion();
        if (!exhaustion || !at)
        {
            return;
        }
        std::vector<ReportNote> notes;
        size_t elsewhere = 0;
        for (const ComptimeFrame& frame : exhaustion->trace)
        {
            if (frame.module != &module)
            {
                ++elsewhere;
                continue;
            }
            const uint32_t end = static_cast<uint32_t>(module.source.find('\n', frame.offset));
            const uint32_t length =
                (end == static_cast<uint32_t>(std::string::npos) ? static_cast<uint32_t>(module.source.size()) : end)
                - frame.offset;
            notes.push_back(
                ReportNote{frame.offset, length, say("шаг в `", "a step in `") + frame.function + say("`", "`")});
        }
        reportNode(319, at,
            say("вычисление `компил` превысило бюджет в ", "the `компил` evaluation exceeded the budget of ")
                + std::to_string(exhaustion->budget)
                + say(" шагов; бюджет поднимает флаг `--бюджет-компил`", " steps; the `--бюджет-компил` flag raises it")
                + (elsewhere == 0 ? std::string()
                                  : say("; кадров в других модулях: ", "; frames in other modules: ")
                            + std::to_string(elsewhere)),
            std::move(notes));
    }

    TypePtr memberTypeOf(SourceModule* context, const SyntaxNodeView& node)
    {
        if (const TypeDecl* decl = memberType(context, node))
        {
            return namedType(decl, std::vector<TypePtr>(decl->parameters.size(), unknownType()));
        }
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const std::optional<SyntaxToken> member = node.token(Identifier);
        const std::optional<SyntaxToken> head =
            parts.empty() || parts.front().kind() != NameExpr ? std::nullopt : parts.front().token(Identifier);
        const Entry* entry = head && member ? declarations.lookup(context, nameKey(head->text)) : nullptr;
        if (entry == nullptr || entry->kind != EntryKind::Module || entry->target == nullptr)
        {
            return unknownType();
        }
        const Entry* found = declarations.lookup(entry->target, nameKey(member->text));
        return found != nullptr && found->kind == EntryKind::Const
            ? aliasedType(found->constant, TypeContext{entry->target, {}, nullptr})
            : unknownType();
    }

    const TypeDecl* memberType(SourceModule* context, const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const std::optional<SyntaxToken> member = node.token(Identifier);
        if (parts.empty() || !member || parts.front().kind() != NameExpr)
        {
            return nullptr;
        }
        const std::optional<SyntaxToken> head = parts.front().token(Identifier);
        const Entry* entry = head ? declarations.lookup(context, nameKey(head->text)) : nullptr;
        if (entry == nullptr || entry->kind != EntryKind::Module || entry->target == nullptr)
        {
            return nullptr;
        }
        const Entry* found = declarations.lookup(entry->target, nameKey(member->text));
        return found != nullptr && found->kind == EntryKind::Type ? found->type : nullptr;
    }

    TypePtr resolveGeneric(const SyntaxNodeView& node, const TypeContext& context)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.empty())
        {
            return unknownType();
        }
        const SyntaxNodeView callee = parts.front();
        const TypeDecl* decl = nullptr;
        if (callee.kind() == NameExpr)
        {
            const std::optional<SyntaxToken> name = callee.token(Identifier);
            if (name && nameKey(name->text) == "Вектор")
            {
                auto vector = std::make_shared<Type>();
                vector->kind = TypeKind::Vector;
                const SyntaxNodeView arguments = node.node(ArgList);
                const std::vector<SyntaxNodeView> values =
                    arguments ? arguments.nodes() : std::vector<SyntaxNodeView>();
                vector->inner = values.empty() ? unknownType() : resolveType(values.front(), context);
                vector->builtin = values.size() > 1 ? lengthText(values[1], context) : "_";
                return vector;
            }
            const Entry* entry = name ? declarations.lookup(context.module, nameKey(name->text)) : nullptr;
            decl = entry != nullptr && entry->kind == EntryKind::Type ? entry->type : nullptr;
            if (entry != nullptr && entry->kind == EntryKind::Function && returnsType(*entry->function))
            {
                const SyntaxNodeView arguments = node.node(ArgList);
                return evaluateTypeCall(
                    *entry->function, arguments ? arguments.nodes() : std::vector<SyntaxNodeView>(), context, node);
            }
        }
        else if (callee.kind() == FieldExpr)
        {
            decl = memberType(context.module, callee);
            if (decl == nullptr)
            {
                return memberTypeOf(context.module, callee);
            }
        }
        if (decl == nullptr)
        {
            return unknownType();
        }
        std::vector<TypePtr> arguments;
        std::vector<SyntaxNodeView> argumentNodes;
        if (const SyntaxNodeView list = node.node(ArgList))
        {
            argumentNodes = list.nodes();
        }
        for (size_t index = 0; index < decl->parameters.size(); ++index)
        {
            arguments.push_back(
                index < argumentNodes.size() ? resolveType(argumentNodes[index], context) : unknownType());
        }
        checkBounds(decl, arguments, argumentNodes);
        return namedType(decl, arguments);
    }

    void checkBounds(
        const TypeDecl* decl, const std::vector<TypePtr>& arguments, const std::vector<SyntaxNodeView>& nodes)
    {
        for (size_t index = 0; index < decl->bounds.size() && index < arguments.size() && index < nodes.size(); ++index)
        {
            if (!decl->bounds[index] || !isKnown(arguments[index]))
            {
                continue;
            }
            TypeContext boundContext{decl->module, {}, nullptr};
            const TypePtr bound = resolveType(decl->bounds[index], boundContext);
            if (!bound || bound->kind != TypeKind::Named || bound->decl->kind != DeclKind::Trait)
            {
                continue;
            }
            if (implements(arguments[index], bound->decl))
            {
                continue;
            }
            const std::string key = decl->key + "|" + std::to_string(index) + "|" + show(arguments[index]);
            if (!reportedBounds.insert(key).second)
            {
                continue;
            }
            reportNode(312, nodes[index],
                say("тип `", "type `") + show(arguments[index])
                    + say("` не реализует типаж `", "` does not implement trait `") + bound->decl->display
                    + say("`, которого требует параметр `", "` required by parameter `")
                    + decl->parameterDisplays[index] + say("` типа `", "` of type `") + decl->display + "`");
        }
    }

    bool checkFunctionBounds(const FunctionInfo& function,
        const std::vector<std::pair<std::string, SyntaxNodeView>>& parameters, const TypeContext& context,
        const std::map<std::string, SyntaxNodeView>& sources)
    {
        bool satisfied = true;
        for (const auto& [key, parameter] : parameters)
        {
            const auto source = sources.find(key);
            const auto argument = context.substitution.find(key);
            const std::vector<SyntaxNodeView> parts = parameter.nodes();
            if (source == sources.end() || argument == context.substitution.end() || parts.empty())
            {
                continue;
            }
            const TypePtr given = refined(argument->second);
            const bool rigid = rigidParameter(given);
            if (given && given->kind == TypeKind::Parameter && !rigid)
            {
                continue;
            }
            if (!rigid && !isKnown(given))
            {
                continue;
            }
            const TypePtr bound = resolveType(parts.front(), TypeContext{function.module, {}, nullptr, {}});
            if (!bound || bound->kind != TypeKind::Named || bound->decl->kind != DeclKind::Trait
                || (rigid ? boundedBy(given, bound->decl) : implements(given, bound->decl)))
            {
                continue;
            }
            const std::optional<SyntaxToken> name = parameter.token(Identifier);
            satisfied = false;
            reportNode(312, source->second,
                say("тип `", "type `") + show(given) + say("` не реализует типаж `", "` does not implement trait `")
                    + bound->decl->display + say("`, которого требует параметр `", "` required by parameter `")
                    + (name ? normalizedName(name->text) : std::string()) + say("` функции `", "` of function `")
                    + function.display + "`");
        }
        return satisfied;
    }

    bool boundedBy(const TypePtr& parameter, const TypeDecl* trait) const
    {
        const auto found = typeContext.bounds.find(parameter->builtin);
        return found != typeContext.bounds.end()
            && std::any_of(
                found->second.begin(), found->second.end(), [&](const TypePtr& bound) { return bound->decl == trait; });
    }

    bool implements(const TypePtr& type, const TypeDecl* trait) const
    {
        if (!isKnown(type))
        {
            return true;
        }
        if (type->kind == TypeKind::Named)
        {
            return declarations.hasImpl(trait, type->decl, "");
        }
        const bool scalar = type->kind == TypeKind::Integer || type->kind == TypeKind::Float
            || type->kind == TypeKind::Bool || type->kind == TypeKind::Char || type->kind == TypeKind::Str;
        if (!scalar)
        {
            return true;
        }
        const std::string name = type->builtin.empty() ? typeText(type, nullptr, nullptr) : type->builtin;
        if (declarations.hasImpl(trait, nullptr, name))
        {
            return true;
        }
        const bool core = trait->key == "Равенство" || trait->key == "Сравнение" || trait->key == "Показ"
            || trait->key == "Хеширование";
        if (!core)
        {
            return true;
        }
        return !(trait->key == "Хеширование" && type->kind == TypeKind::Float);
    }

    void checkItem(const SyntaxNodeView& item)
    {
        switch (item.kind())
        {
        case ConstDecl:
            checkConst(item);
            return;
        case StructDecl:
            checkRecursiveStruct(item);
            return;
        case ImplDecl:
            checkImpl(item);
            return;
        case FunctionDecl:
            checkFunction(item, nullptr);
            return;
        default:
            return;
        }
    }

    void checkConst(const SyntaxNodeView& item)
    {
        std::vector<SyntaxNodeView> parts;
        for (const SyntaxNodeView& child : item.nodes())
        {
            if (child.kind() != Attribute)
            {
                parts.push_back(child);
            }
        }
        TypeContext context{&module, {}, nullptr};
        typeContext = context;
        if (parts.size() >= 2 && item.hasToken(Colon))
        {
            const TypePtr declared = resolveType(parts[0], context);
            scopes.assign(1, {});
            const TypePtr value = infer(parts[1], declared);
            expectCompatible(value, declared, parts[1], parts[0]);
        }
        if (!parts.empty() && !item.hasToken(Colon) && literalExpression(parts.back()))
        {
            checkLiteralValue(parts.back(), 0, builtinType("ц64"));
        }
        if (!parts.empty() && evaluator && parts.back().kind() != Literal
            && resolveType(parts.back(), context)->kind == TypeKind::Unknown)
        {
            evaluator->evaluateValue(parts.back(), module);
            reportExhaustion(parts.back());
        }
    }

    void checkRecursiveStruct(const SyntaxNodeView& item)
    {
        const std::optional<SyntaxToken> name = item.token(Identifier);
        const Entry* entry = name ? declarations.lookup(&module, nameKey(name->text)) : nullptr;
        if (entry == nullptr || entry->kind != EntryKind::Type)
        {
            return;
        }
        const TypeDecl* decl = entry->type;
        TypeContext context{&module, {}, nullptr};
        for (size_t index = 0; index < decl->parameters.size(); ++index)
        {
            context.substitution[decl->parameters[index]] = parameterType(decl->parameterDisplays[index]);
        }
        for (const FieldDecl& field : decl->fields)
        {
            std::set<const TypeDecl*> visited;
            if (containsByValue(resolveType(field.type, context), decl, visited))
            {
                report(315, field.offset, field.length,
                    say("структура `", "struct `") + decl->display
                        + say("` содержит себя по значению: её размер бесконечен; ссылку дают `?&",
                            "` contains itself by value: its size is infinite; use `?&")
                        + decl->display + say("` и `Уник(", "` or `Уник(") + decl->display + ")`");
            }
        }
    }

    TypePtr parameterType(const std::string& display) const
    {
        auto type = std::make_shared<Type>();
        type->kind = TypeKind::Parameter;
        type->builtin = display;
        return type;
    }

    TypePtr placeholderType(const std::string& display)
    {
        auto type = std::make_shared<Type>();
        type->kind = TypeKind::Parameter;
        type->builtin = display;
        type->placeholder = ++placeholderCount;
        return type;
    }

    bool containsByValue(const TypePtr& type, const TypeDecl* target, std::set<const TypeDecl*>& visited)
    {
        if (!type)
        {
            return false;
        }
        switch (type->kind)
        {
        case TypeKind::Optional:
        case TypeKind::Array:
        case TypeKind::Vector:
            return containsByValue(type->inner, target, visited);
        case TypeKind::Tuple:
            return std::any_of(type->arguments.begin(), type->arguments.end(),
                [&](const TypePtr& element) { return containsByValue(element, target, visited); });
        case TypeKind::Named:
        {
            if (type->decl == target)
            {
                return true;
            }
            if (type->decl->kind == DeclKind::Trait || !visited.insert(type->decl).second)
            {
                return false;
            }
            TypeContext context{type->decl->module, {}, nullptr};
            for (size_t index = 0; index < type->decl->parameters.size(); ++index)
            {
                context.substitution[type->decl->parameters[index]] =
                    index < type->arguments.size() ? type->arguments[index] : unknownType();
            }
            for (const FieldDecl& field : type->decl->fields)
            {
                if (containsByValue(resolveType(field.type, context), target, visited))
                {
                    return true;
                }
            }
            for (const VariantDecl& variant : type->decl->variants)
            {
                for (const SyntaxNodeView& payload : variant.payload)
                {
                    if (containsByValue(resolveType(payload, context), target, visited))
                    {
                        return true;
                    }
                }
            }
            return false;
        }
        default:
            return false;
        }
    }

    void checkImpl(const SyntaxNodeView& item)
    {
        const ImplInfo* impl = nullptr;
        for (const ImplInfo& candidate : declarations.impls)
        {
            if (candidate.module == &module && candidate.node.offset() == item.offset())
            {
                impl = &candidate;
            }
        }
        if (const SyntaxNodeView list = item.node(MethodList))
        {
            for (const SyntaxNodeView& member : list.nodes())
            {
                if (member.kind() == FunctionDecl)
                {
                    checkFunction(member, impl != nullptr ? impl->target : nullptr);
                }
            }
        }
        if (impl == nullptr || impl->builtin || impl->trait == nullptr || item.node(MethodList))
        {
            return;
        }
        const TypeDecl* trait = impl->trait;
        const SyntaxNodeView signatures = trait->node.node(SignatureList);
        std::vector<SyntaxNodeView> required;
        if (signatures)
        {
            for (const SyntaxNodeView& signature : signatures.nodes())
            {
                if (signature.kind() == Signature)
                {
                    required.push_back(signature);
                }
            }
        }
        const bool derivable = trait->key == "Равенство" || trait->key == "Сравнение" || trait->key == "Хеширование"
            || trait->key == "Показ";
        const std::string targetName = impl->target != nullptr ? impl->target->display : impl->builtinTarget;
        bool ownMethods = !required.empty();
        for (const SyntaxNodeView& signature : required)
        {
            const std::vector<SyntaxToken> names = signature.tokens();
            const auto name = std::find_if(
                names.begin(), names.end(), [](const SyntaxToken& token) { return token.kind == Identifier; });
            if (name == names.end())
            {
                continue;
            }
            const std::string methodKey = nameKey(name->text);
            if (declarations.method(impl->target, impl->builtinTarget, methodKey) != nullptr)
            {
                continue;
            }
            ownMethods = false;
            if (derivable)
            {
                continue;
            }
            reportNode(311, item,
                say("у `", "`") + targetName + say("` нет метода `", "` has no method `") + normalizedName(name->text)
                    + say("`, которого требует типаж `", "` required by trait `") + trait->display + "`",
                {ReportNote{name->offset, static_cast<uint32_t>(name->text.size()),
                    say("метод объявлен в типаже здесь", "the method is declared in the trait here")}});
        }
        if (derivable && !ownMethods && impl->target != nullptr)
        {
            checkDerivation(item, *impl);
        }
    }

    void checkDerivation(const SyntaxNodeView& item, const ImplInfo& impl)
    {
        const TypeDecl* target = impl.target;
        TypeContext context{target->module, {}, nullptr};
        for (size_t index = 0; index < target->parameters.size(); ++index)
        {
            context.substitution[target->parameters[index]] = parameterType(target->parameterDisplays[index]);
        }
        for (const FieldDecl& field : target->fields)
        {
            const TypePtr type = resolveType(field.type, context);
            if (implements(type, impl.trait))
            {
                continue;
            }
            reportNode(313, item,
                "`" + impl.trait->display + say("` для `", "` for `") + target->display
                    + say("` не выводится: у поля `", "` cannot be derived: field `") + field.display
                    + say("` типа `", "` of type `") + show(type) + say("` его нет", "` lacks it"),
                {ReportNote{field.offset, field.length, say("поле объявлено здесь", "field declared here")}});
            return;
        }
    }

    struct FunctionScope
    {
        TypePtr result;
        std::string name;
        uint32_t nameOffset = 0;
        uint32_t nameLength = 0;
        bool open = false;
        bool known = true;
        bool checkResult = false;
        SyntaxNodeView resultNode;
        TypePtr returned = nullptr;
    };

    void checkFunction(const SyntaxNodeView& item, const TypeDecl* implTarget)
    {
        const SyntaxNodeView signature = item.node(Signature);
        const SyntaxNodeView body = item.node(Block);
        if (!signature)
        {
            return;
        }
        reportedBounds.clear();
        TypeContext context{&module, {}, nullptr};
        scopes.assign(1, {});
        FunctionScope function;
        regionContext = false;
        std::vector<SyntaxToken> names;
        for (const SyntaxToken& token : signature.tokens())
        {
            if (token.kind == Identifier)
            {
                names.push_back(token);
            }
        }
        const bool method = signature.hasToken(Dot);
        selfMutable = mutatesSelf(signature);
        selfReference = borrowsSelf(signature);
        if (names.empty())
        {
            return;
        }
        const SyntaxToken name = method && names.size() >= 2 ? names[1] : names.front();
        function.name = normalizedName(name.text);
        function.nameOffset = name.offset;
        function.nameLength = static_cast<uint32_t>(name.text.size());
        function.open = item.hasToken(KwPub) || signature.hasToken(KwPub);
        TypePtr selfType;
        if (method)
        {
            const Entry* owner = declarations.lookup(&module, nameKey(names.front().text));
            std::vector<TypePtr> arguments;
            if (const SyntaxNodeView parameters = signature.node(ComptimeParamList))
            {
                for (const SyntaxNodeView& parameter : parameters.nodes())
                {
                    if (const std::optional<SyntaxToken> parameterName = parameter.token(Identifier))
                    {
                        const TypePtr type = boundOrParameter(*parameterName);
                        context.substitution[nameKey(parameterName->text)] = type;
                        arguments.push_back(type);
                        recordBound(parameter, type, context);
                    }
                }
            }
            selfType = owner != nullptr && owner->kind == EntryKind::Type ? namedType(owner->type, arguments)
                                                                          : builtinType(nameKey(names.front().text));
        }
        else if (implTarget != nullptr)
        {
            selfType = namedType(implTarget, std::vector<TypePtr>(implTarget->parameters.size(), unknownType()));
        }
        context.selfType = selfType;
        regionContext = requiresRegion(signature);
        bool afterArrow = false;
        signature.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterArrow = afterArrow || token->kind == Arrow;
                return;
            }
            if (child.kind() == ParamList)
            {
                declareParameters(child, context, selfType);
            }
            else if (afterArrow && !function.resultNode)
            {
                function.resultNode = child;
                function.result = resolveType(child, context);
            }
        });
        if (!function.result)
        {
            function.result = builtinType("пусто");
        }
        typeContext = context;
        if (facts != nullptr && functions.empty())
        {
            facts->self = context.selfType;
            facts->result = function.result;
        }
        functions.push_back(function);
        if (body)
        {
            checkBlock(body);
            checkCompletion(function, body);
        }
        functions.pop_back();
    }

    TypePtr boundOrParameter(const SyntaxToken& name) const
    {
        if (instanceBindings != nullptr)
        {
            if (const auto bound = instanceBindings->find(nameKey(name.text)); bound != instanceBindings->end())
            {
                return bound->second;
            }
        }
        return parameterType(normalizedName(name.text));
    }

    bool typeParameter(const SyntaxNodeView& parameter, SourceModule* owner)
    {
        const std::vector<SyntaxNodeView> parts = parameter.nodes();
        if (parts.empty())
        {
            return false;
        }
        const std::optional<SyntaxToken> boundName = parts.front().token(Identifier);
        if (boundName && nameKey(boundName->text) == "тип")
        {
            return true;
        }
        const TypePtr bound = resolveType(parts.front(), TypeContext{owner, {}, nullptr, {}});
        return bound->kind == TypeKind::Named && bound->decl->kind == DeclKind::Trait;
    }

    void maybeInstantiate(const FunctionInfo& function, const TypeContext& context,
        const std::vector<std::pair<std::string, SyntaxNodeView>>& comptimeParameters, const SyntaxNodeView& call)
    {
        checkZeroedElements(function, context, comptimeParameters, call);
        if (function.builtin || !function.item.node(Block) || function.module == nullptr
            || function.module->kind != ModuleKind::Source)
        {
            return;
        }
        std::map<std::string, TypePtr> bindings;
        std::vector<std::pair<std::string, TypePtr>> ordered;
        const auto bind = [&](const std::string& key) -> bool
        {
            const auto found = context.substitution.find(key);
            if (found == context.substitution.end() || !isKnown(found->second))
            {
                return false;
            }
            bindings[key] = found->second;
            ordered.emplace_back(key, found->second);
            return true;
        };
        for (const std::string& key : function.ownerParameters)
        {
            if (!bind(key))
            {
                return;
            }
        }
        for (const auto& [key, parameter] : comptimeParameters)
        {
            if (typeParameter(parameter, function.module) && !bind(key))
            {
                return;
            }
        }
        if (!bindings.empty())
        {
            instantiate(function, bindings, ordered, call);
        }
    }

    Checker* checkerFor(SourceModule* owner)
    {
        if (owner == &module)
        {
            return this;
        }
        auto [found, inserted] = nested.try_emplace(owner, nullptr);
        if (inserted)
        {
            found->second = std::make_unique<Checker>(
                program, static_cast<SourceModule&>(*owner), language, instantiations, sharedDeclarations);
            found->second->attach(factory);
        }
        return found->second.get();
    }

    void checkZeroedElements(const FunctionInfo& function, const TypeContext& context,
        const std::vector<std::pair<std::string, SyntaxNodeView>>& comptimeParameters, const SyntaxNodeView& call)
    {
        if (!function.builtin || function.owner == nullptr || function.owner->key != nameKey("Регион")
            || function.key != nameKey("выделитьСрез"))
        {
            return;
        }
        for (const auto& [key, parameter] : comptimeParameters)
        {
            const auto found = context.substitution.find(key);
            if (found != context.substitution.end() && !zeroable(found->second))
            {
                reportNode(331, call,
                    say("`выделитьСрез` заполняет срез нулевыми значениями, а у `",
                        "`выделитьСрез` fills the slice with zero values, and `")
                        + show(found->second) + say("` его нет", "` has none"));
            }
        }
    }

    bool zeroable(const TypePtr& type)
    {
        std::set<const TypeDecl*> visiting;
        return zeroable(type, visiting);
    }

    bool zeroable(const TypePtr& type, std::set<const TypeDecl*>& visiting)
    {
        const TypePtr value = refined(type);
        if (!value)
        {
            return true;
        }
        const auto all = [&](const std::vector<TypePtr>& items)
        {
            return std::all_of(
                items.begin(), items.end(), [&](const TypePtr& item) { return zeroable(item, visiting); });
        };
        switch (value->kind)
        {
        case TypeKind::Reference:
        case TypeKind::Pointer:
        case TypeKind::Function:
        case TypeKind::Never:
        case TypeKind::Meta:
            return false;
        case TypeKind::Slice:
            return value->builtin != SENTINEL;
        case TypeKind::Array:
            return zeroable(value->inner, visiting);
        case TypeKind::Tuple:
            return all(value->arguments);
        case TypeKind::Named:
            if (value->builtin == DYN_MARK || value->decl->kind != DeclKind::Struct)
            {
                return false;
            }
            return !visiting.insert(value->decl).second
                || all(checkerFor(static_cast<SourceModule*>(value->decl->module))->fieldTypes(value));
        default:
            return true;
        }
    }

    void instantiate(const FunctionInfo& function, const std::map<std::string, TypePtr>& bindings,
        const std::vector<std::pair<std::string, TypePtr>>& ordered, const SyntaxNodeView& call)
    {
        std::string key = function.module->name + ":" + std::to_string(function.item.offset());
        std::string shown;
        for (const auto& [name, type] : ordered)
        {
            key += "|" + name + "=" + typeText(type, nullptr, nullptr);
            shown += (shown.empty() ? "`" : ", `") + displayName(name, function) + " = " + show(type) + "`";
        }
        if (!instantiations->started.insert(key).second)
        {
            return;
        }
        if (instantiations->depth >= INSTANTIATION_LIMIT)
        {
            reportNode(325, call,
                say("подстановка `компил`-параметров глубже ", "`компил` substitution is nested deeper than ")
                    + std::to_string(INSTANTIATION_LIMIT) + say(" уровней: `", " levels: `") + function.display
                    + say("` подставляет сам себя с растущими типами", "` instantiates itself with growing types"));
            return;
        }
        Checker* target = checkerFor(function.module);
        ++instantiations->depth;
        const std::set<std::pair<uint16_t, uint32_t>> base = target->baseReports(function);
        const std::vector<Report> found = target->captureCheck(function, &bindings);
        --instantiations->depth;
        for (const Report& inner : found)
        {
            if (base.contains({inner.code, inner.offset}))
            {
                continue;
            }
            emitInstanceReport(inner, *target, function, shown, call);
        }
    }

    static std::string displayName(const std::string& key, const FunctionInfo& function)
    {
        std::string result = key;
        if (const SyntaxNodeView list = function.signature.node(ParamList))
        {
            for (const SyntaxNodeView& parameter : list.nodes())
            {
                const std::optional<SyntaxToken> name = parameter.token(Identifier);
                if (name && nameKey(name->text) == key)
                {
                    result = normalizedName(name->text);
                }
            }
        }
        if (const SyntaxNodeView list = function.signature.node(ComptimeParamList))
        {
            for (const SyntaxNodeView& parameter : list.nodes())
            {
                const std::optional<SyntaxToken> name = parameter.token(Identifier);
                if (name && nameKey(name->text) == key)
                {
                    result = normalizedName(name->text);
                }
            }
        }
        return result;
    }

    void emitInstanceReport(const Report& inner, const Checker& origin, const FunctionInfo& function,
        const std::string& shown, const SyntaxNodeView& call)
    {
        const uint32_t end = call.offset() + static_cast<uint32_t>(text(call).size());
        if (!reported.insert({inner.code, call.offset()}).second)
        {
            return;
        }
        std::string message = inner.code == 325 ? inner.message
                                                : say("при подстановке ", "with ") + shown + say(" в `", " in `")
                + function.display + "`: " + inner.message;
        std::vector<ReportNote> notes;
        if (&origin == this)
        {
            notes.push_back(ReportNote{
                inner.offset, inner.length, say("здесь в теле `", "here in the body of `") + function.display + "`"});
            for (const ReportNote& note : inner.notes)
            {
                const bool repeated = std::any_of(notes.begin(), notes.end(),
                    [&](const ReportNote& seen) { return seen.offset == note.offset && seen.text == note.text; });
                if (!repeated)
                {
                    notes.push_back(note);
                }
            }
        }
        else
        {
            const auto [line, column] = origin.position(inner.offset);
            message += say(" (модуль `", " (module `") + origin.module.name + "`, " + std::to_string(line) + ":"
                + std::to_string(column) + ")";
        }
        reports.push_back(Report{inner.code, call.offset(), end - call.offset(), std::move(message), std::move(notes)});
    }

    std::pair<uint32_t, uint32_t> position(uint32_t offset) const
    {
        uint32_t line = 1;
        uint32_t lineStart = 0;
        for (uint32_t index = 0; index < offset && index < module.source.size(); ++index)
        {
            if (module.source[index] == '\n')
            {
                ++line;
                lineStart = index + 1;
            }
        }
        uint32_t column = 1;
        for (uint32_t index = lineStart; index < offset && index < module.source.size(); ++index)
        {
            const auto byte = static_cast<unsigned char>(module.source[index]);
            column += (byte & 0xC0) != 0x80 ? 1 : 0;
        }
        return {line, column};
    }

    std::set<std::pair<uint16_t, uint32_t>> baseReports(const FunctionInfo& function)
    {
        if (const auto cached = bases.find(&function); cached != bases.end())
        {
            return cached->second;
        }
        std::set<std::pair<uint16_t, uint32_t>> keys;
        bases[&function] = keys;
        for (const Report& found : captureCheck(function, nullptr))
        {
            keys.insert({found.code, found.offset});
        }
        bases[&function] = keys;
        return keys;
    }

    std::vector<Report> captureCheck(
        const FunctionInfo& function, const std::map<std::string, TypePtr>* bindings, Facts* target = nullptr)
    {
        Facts* savedFacts = facts;
        facts = target;
        std::vector<Report> savedReports;
        std::swap(savedReports, reports);
        std::set<std::pair<uint16_t, uint32_t>> savedReported;
        std::swap(savedReported, reported);
        std::vector<std::map<std::string, LocalInfo>> savedScopes;
        std::swap(savedScopes, scopes);
        std::deque<FunctionScope> savedFunctions;
        std::swap(savedFunctions, functions);
        std::map<std::string, TypePtr> savedRefinements;
        std::swap(savedRefinements, refinements);
        std::set<std::string> savedBounds;
        std::swap(savedBounds, reportedBounds);
        const TypeContext savedContext = typeContext;
        const int savedOpen = openComptime;
        const bool savedRegion = regionContext;
        const std::map<std::string, TypePtr>* savedBindings = instanceBindings;
        std::map<NodeKey, LiteralSite> savedPending;
        std::swap(savedPending, pendingLiterals);
        std::set<NodeKey> savedSettled;
        std::swap(savedSettled, settledLiterals);
        openComptime = 0;
        instanceBindings = bindings;
        checkFunction(function.item, function.signature.hasToken(Dot) ? nullptr : function.owner);
        settlePendingLiterals();
        std::swap(savedPending, pendingLiterals);
        std::swap(savedSettled, settledLiterals);
        std::vector<Report> captured = std::move(reports);
        instanceBindings = savedBindings;
        regionContext = savedRegion;
        openComptime = savedOpen;
        typeContext = savedContext;
        std::swap(savedBounds, reportedBounds);
        std::swap(savedRefinements, refinements);
        std::swap(savedFunctions, functions);
        std::swap(savedScopes, scopes);
        std::swap(savedReported, reported);
        reports = std::move(savedReports);
        facts = savedFacts;
        return captured;
    }

    void declareParameters(const SyntaxNodeView& list, TypeContext& context, const TypePtr& selfType)
    {
        for (const SyntaxNodeView& parameter : list.nodes())
        {
            if (parameter.kind() != Param)
            {
                continue;
            }
            if (parameter.hasToken(KwSelf))
            {
                continue;
            }
            const std::optional<SyntaxToken> name = parameter.token(Identifier);
            if (!name)
            {
                continue;
            }
            if (parameter.hasToken(KwComptime))
            {
                const TypePtr type = boundOrParameter(*name);
                context.substitution[nameKey(name->text)] = type;
                scopes.back()[nameKey(name->text)] = LocalInfo{makeMeta(type), name->offset};
                recordBound(parameter, type, context);
                continue;
            }
            const std::vector<SyntaxNodeView> parts = parameter.nodes();
            const TypePtr type =
                parameter.hasToken(Ellipsis) || parts.empty() ? unknownType() : resolveType(parts.front(), context);
            bind(*name, type, parameter.hasToken(KwMut));
        }
        (void)selfType;
    }

    void recordBound(const SyntaxNodeView& parameter, const TypePtr& type, TypeContext& context)
    {
        const std::vector<SyntaxNodeView> parts = parameter.nodes();
        if (parts.empty())
        {
            return;
        }
        const TypePtr bound = resolveType(parts.front(), context);
        if (bound && bound->kind == TypeKind::Named && bound->decl->kind == DeclKind::Trait)
        {
            context.bounds[type->builtin].push_back(bound);
        }
    }

    static bool declaresType(const SyntaxNodeView& node)
    {
        const std::optional<SyntaxToken> name = node.token(Identifier);
        return name && nameKey(name->text) == "тип";
    }

    TypePtr makeMeta(const TypePtr& inner) const
    {
        auto type = std::make_shared<Type>();
        type->kind = TypeKind::Meta;
        type->inner = inner;
        return type;
    }

    TypePtr selfValueType() const
    {
        const TypePtr owner = typeContext.selfType ? typeContext.selfType : unknownType();
        return selfReference ? referenceTo(owner, selfMutable) : owner;
    }

    static bool borrowsSelf(const SyntaxNodeView& signature)
    {
        const SyntaxNodeView list = signature.node(ParamList);
        if (!list)
        {
            return false;
        }
        const std::vector<SyntaxNodeView> parameters = list.nodes();
        return std::any_of(parameters.begin(), parameters.end(),
            [](const SyntaxNodeView& parameter) { return parameter.hasToken(KwSelf) && parameter.hasToken(Amp); });
    }

    void checkBlock(const SyntaxNodeView& block)
    {
        scopes.emplace_back();
        for (const SyntaxNodeView& statement : block.nodes())
        {
            checkStatement(statement);
        }
        scopes.pop_back();
    }

    void bind(const SyntaxToken& name, const TypePtr& type, bool mutableBinding = false)
    {
        scopes.back()[nameKey(name.text)] = LocalInfo{type, name.offset, mutableBinding};
        if (facts != nullptr)
        {
            facts->locals[name.offset] = refined(type);
        }
    }

    void noteName(const SyntaxNodeView& node, NameFact fact)
    {
        if (facts != nullptr)
        {
            facts->names[nodeKey(node)] = std::move(fact);
        }
    }

    void noteCall(const SyntaxNodeView& node, CallFact fact)
    {
        if (facts != nullptr)
        {
            facts->calls[nodeKey(node)] = std::move(fact);
        }
    }

    void noteExpected(const SyntaxNodeView& node, const TypePtr& expected)
    {
        if (node)
        {
            settleLiteral(node, expected);
        }
        if (facts != nullptr && node && isKnown(refined(expected)))
        {
            facts->expected[nodeKey(node)] = refined(expected);
        }
    }

    void noteVariant(const SyntaxNodeView& node, const TypePtr& type, const std::string& variant)
    {
        CallFact fact;
        fact.kind = CalleeKind::Variant;
        fact.result = type;
        fact.name = variant;
        noteCall(node, std::move(fact));
    }

    const LocalInfo* local(const std::string& key) const
    {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
        {
            if (const auto found = scope->find(key); found != scope->end())
            {
                return &found->second;
            }
        }
        return nullptr;
    }

    static TypePtr settled(const TypePtr& type)
    {
        if (type && type->kind == TypeKind::LiteralInteger)
        {
            return builtinType("ц64");
        }
        if (type && type->kind == TypeKind::LiteralFloat)
        {
            return builtinType("в64");
        }
        return type ? type : unknownType();
    }

    void expectSize(const TypePtr& actual, const SyntaxNodeView& node)
    {
        const TypePtr value = valueOf(actual);
        const TypePtr size = builtinType("разм");
        if (isNumeric(value) && value->builtin != "разм" && openComptime == 0)
        {
            reportConversion(size, value, node);
            return;
        }
        expectCompatible(value, size, node, SyntaxNodeView());
    }

    void expectCondition(const SyntaxNodeView& node)
    {
        const TypePtr boolean = builtinType("бул");
        expectCompatible(infer(node, boolean), boolean, node, SyntaxNodeView());
    }

    TypePtr valueOf(const TypePtr& type) const
    {
        return refined(stripReferences(type));
    }

    static bool integerKind(const TypePtr& type)
    {
        return type && (type->kind == TypeKind::Integer || type->kind == TypeKind::LiteralInteger);
    }

    static bool literalKind(const TypePtr& type)
    {
        return type && (type->kind == TypeKind::LiteralInteger || type->kind == TypeKind::LiteralFloat);
    }

    void expectInteger(const TypePtr& actual, const SyntaxNodeView& node)
    {
        const TypePtr value = valueOf(actual);
        if (!concrete(value) || integerKind(value))
        {
            return;
        }
        reportNode(303, node, say("ожидалось целое, а получен `", "expected an integer, found `") + show(value) + "`");
    }

    static bool assignableKind(SyntaxKind kind)
    {
        return kind == NameExpr || kind == FieldExpr || kind == IndexExpr;
    }

    bool assignable(const SyntaxNodeView& target, bool plain) const
    {
        if (assignableKind(target.kind()))
        {
            return true;
        }
        const std::vector<SyntaxNodeView> parts = target.nodes();
        switch (target.kind())
        {
        case PrefixExpr:
            return target.hasToken(Star);
        case ParenExpr:
            return !parts.empty() && assignable(parts.front(), plain);
        case Placeholder:
            return plain;
        case TupleExpr:
            return plain && std::all_of(parts.begin(), parts.end(), [&](const SyntaxNodeView& part) {
                return assignable(part, plain);
            });
        case CompoundLiteral:
            return plain;
        case CallExpr:
        {
            const std::optional<SyntaxToken> variant =
                parts.empty() || parts.front().kind() != NameExpr ? std::nullopt : parts.front().token(Identifier);
            return plain && variant && startsUppercase(variant->text);
        }
        default:
            return false;
        }
    }

    bool completes(const SyntaxNodeView& node) const
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const auto all = [&](auto begin)
        { return std::all_of(begin, parts.end(), [&](const SyntaxNodeView& part) { return completes(part); }); };
        switch (node.kind())
        {
        case Block:
            return all(parts.begin());
        case ReturnStmt:
        case BreakStmt:
        case ContinueStmt:
            return false;
        case IfStmt:
        {
            if (const auto decided = decisions.find(node.offset()); decided != decisions.end())
            {
                const size_t chosen = decided->second ? 1 : 2;
                return chosen >= parts.size() || completes(parts[chosen]);
            }
            return parts.size() < 3 || completes(parts[1]) || completes(parts[2]);
        }
        case LoopStmt:
        {
            const bool conditional = std::any_of(
                parts.begin(), parts.end(), [](const SyntaxNodeView& part) { return part.kind() != Block; });
            const std::optional<SyntaxToken> label = node.hasToken(Colon) ? node.token(Identifier) : std::nullopt;
            return conditional || breaksOut(node, label ? nameKey(label->text) : std::string(), true);
        }
        case MatchExpr:
        {
            bool arms = false;
            for (const SyntaxNodeView& part : parts)
            {
                if (part.kind() != MatchArm)
                {
                    continue;
                }
                const std::vector<SyntaxNodeView> arm = part.nodes();
                if (arm.size() < 2 || completes(arm.back()))
                {
                    return true;
                }
                arms = true;
            }
            return !arms;
        }
        case ExprStmt:
        case DiscardStmt:
        case BindingStmt:
        case AssignStmt:
        case RegionStmt:
        case ThroughStmt:
        case UnsafeStmt:
        case TogetherStmt:
            return !diverging.contains(node.offset()) && all(parts.begin());
        case DeferStmt:
        case FunctionExpr:
            return true;
        default:
            return !diverging.contains(node.offset());
        }
    }

    static bool breaksOut(const SyntaxNodeView& node, const std::string& label, bool outermost)
    {
        if (node.kind() == BreakStmt)
        {
            const std::optional<SyntaxToken> target = node.token(Identifier);
            return target ? nameKey(target->text) == label : outermost;
        }
        if (node.kind() == FunctionExpr)
        {
            return false;
        }
        const std::vector<SyntaxNodeView> parts = node.nodes();
        return std::any_of(parts.begin(), parts.end(),
            [&](const SyntaxNodeView& part) { return breaksOut(part, label, outermost && part.kind() != LoopStmt); });
    }

    void checkCompletion(const FunctionScope& function, const SyntaxNodeView& body)
    {
        const TypePtr result = function.result;
        if (!result || result->kind == TypeKind::Void || result->kind == TypeKind::Unknown
            || result->kind == TypeKind::Meta || openComptime > 0 || !completes(body))
        {
            return;
        }
        report(328, function.nameOffset, function.nameLength,
            result->kind == TypeKind::Never ? say("`", "`") + function.name
                    + say("` объявлена `-> никогда`, а выполнение доходит до конца тела",
                        "` is declared `-> никогда`, but execution reaches the end of its body")
                                            : say("`", "`") + function.name
                    + say("` не на всех путях возвращает `", "` does not return `") + show(result)
                    + say("`: выполнение доходит до конца тела без `возврат`",
                        "` on every path: execution reaches the end of the body without `возврат`"));
    }

    void checkStatement(const SyntaxNodeView& statement)
    {
        switch (statement.kind())
        {
        case BindingStmt:
            checkBinding(statement);
            return;
        case AssignStmt:
            checkAssignment(statement);
            return;
        case ExprStmt:
            checkExpressionStatement(statement);
            return;
        case DiscardStmt:
            checkDiscard(statement);
            return;
        case ReturnStmt:
            checkReturn(statement);
            return;
        case IfStmt:
            checkIf(statement);
            return;
        case LoopStmt:
            checkLoop(statement);
            return;
        case RegionStmt:
        case ThroughStmt:
        {
            const bool saved = regionContext;
            for (const SyntaxNodeView& child : statement.nodes())
            {
                if (child.kind() == Block)
                {
                    regionContext = true;
                    checkBlock(child);
                    regionContext = saved;
                }
                else
                {
                    infer(child, unknownType());
                }
            }
            return;
        }
        case Block:
            checkBlock(statement);
            return;
        case UnsafeStmt:
            ++unsafeDepth;
            for (const SyntaxNodeView& child : statement.nodes())
            {
                checkBlock(child);
            }
            --unsafeDepth;
            return;
        case DeferStmt:
            checkDefer(statement);
            return;
        default:
            for (const SyntaxNodeView& child : statement.nodes())
            {
                if (child.kind() == Block)
                {
                    checkBlock(child);
                }
                else
                {
                    infer(child, unknownType());
                }
            }
            return;
        }
    }

    void checkBinding(const SyntaxNodeView& statement)
    {
        const std::optional<SyntaxToken> name = statement.token(Identifier);
        std::vector<SyntaxNodeView> parts = statement.nodes();
        TypePtr declared;
        size_t valueIndex = 0;
        if (statement.hasToken(Colon) && !parts.empty())
        {
            declared = resolveType(parts.front(), typeContext);
            valueIndex = 1;
        }
        TypePtr value;
        if (valueIndex < parts.size())
        {
            value = infer(parts[valueIndex], declared ? declared : unknownType());
            if (declared)
            {
                expectCompatible(value, declared, parts[valueIndex], parts.front());
            }
        }
        else if (declared && name && !zeroable(declared))
        {
            report(331, name->offset, static_cast<uint32_t>(name->text.size()),
                say("у `", "`") + show(declared)
                    + say("` нет нулевого значения: объявите привязку с начальным значением",
                        "` has no zero value: give the binding an initial value"));
        }
        if (name)
        {
            bind(*name, declared ? declared : settled(value), statement.hasToken(KwMut));
        }
    }

    void noteAssigned(const SyntaxNodeView& target, const TypePtr& type)
    {
        const TypePtr known = refined(type);
        if (isKnown(known))
        {
            module.assigned.try_emplace(nodeKey(target), known);
        }
    }

    void checkAssignment(const SyntaxNodeView& statement)
    {
        const std::vector<SyntaxNodeView> parts = statement.nodes();
        const std::vector<SyntaxToken> operators = statement.tokens();
        if (parts.size() < 2 || operators.empty())
        {
            return;
        }
        const SyntaxNodeView target = parts.front();
        const SyntaxKind operation = operators.front().kind;
        const bool plain = operation == Eq;
        if (!assignable(target, plain))
        {
            reportNode(329, target,
                say("присваивать можно только месту: переменной, полю, элементу или `*ссылке`",
                    "only a place can be assigned: a variable, a field, an element or `*reference`"));
            infer(parts[1], unknownType());
            return;
        }
        if (target.kind() == NameExpr && target.token(Identifier))
        {
            const std::string key = nameKey(target.token(Identifier)->text);
            if (const LocalInfo* existing = local(key))
            {
                noteName(target, NameFact{NameKind::Local, existing->declared, nullptr, nullptr, {}, {}, {}});
                if (facts != nullptr)
                {
                    facts->types[nodeKey(target)] = refined(existing->type);
                }
                const TypePtr type = existing->type;
                if (plain)
                {
                    noteAssigned(target, type);
                    expectCompatible(infer(parts[1], type), type, parts[1], SyntaxNodeView());
                }
                else
                {
                    checkCompound(type, operation, parts[1], statement);
                }
                return;
            }
            const TypePtr value = infer(parts[1], unknownType());
            if (plain)
            {
                bind(*target.token(Identifier), settled(value));
            }
            return;
        }
        if (!plain)
        {
            checkCompound(infer(target, unknownType()), operation, parts[1], statement);
            return;
        }
        if (target.kind() == TupleExpr || target.kind() == CallExpr || target.kind() == CompoundLiteral)
        {
            destructure(target, infer(parts[1], unknownType()));
            return;
        }
        if (target.kind() == Placeholder)
        {
            infer(parts[1], unknownType());
            return;
        }
        const TypePtr type = infer(target, unknownType());
        noteAssigned(target, type);
        expectCompatible(infer(parts[1], type), type, parts[1], SyntaxNodeView());
    }

    static SyntaxKind compoundBase(SyntaxKind kind)
    {
        switch (kind)
        {
        case PlusEq:
            return Plus;
        case MinusEq:
            return Minus;
        case StarEq:
            return Star;
        case SlashEq:
            return Slash;
        case PercentEq:
            return Percent;
        case PlusPercentEq:
            return PlusPercent;
        case MinusPercentEq:
            return MinusPercent;
        case StarPercentEq:
            return StarPercent;
        case ShlEq:
            return Shl;
        case ShrEq:
            return Shr;
        case AmpEq:
            return Amp;
        case BitOrEq:
            return KwBitOr;
        case BitXorEq:
            return KwBitXor;
        default:
            return kind;
        }
    }

    void checkCompound(
        const TypePtr& target, SyntaxKind operation, const SyntaxNodeView& value, const SyntaxNodeView& statement)
    {
        const TypePtr anchor = valueOf(target);
        const TypePtr result =
            combine(target, compoundBase(operation), value, isNumeric(anchor) ? anchor : unknownType(), statement);
        requireCompatible(result, anchor, value);
    }

    void destructure(const SyntaxNodeView& target, const TypePtr& value)
    {
        if (facts != nullptr)
        {
            facts->patterns[nodeKey(target)] = refined(value);
        }
        switch (target.kind())
        {
        case NameExpr:
            if (const std::optional<SyntaxToken> name = target.token(Identifier))
            {
                if (const LocalInfo* existing = local(nameKey(name->text)))
                {
                    noteName(target, NameFact{NameKind::Local, existing->declared, nullptr, nullptr, {}, {}, {}});
                    noteAssigned(target, existing->type);
                    expectCompatible(value, existing->type, target, SyntaxNodeView());
                }
                else
                {
                    bind(*name, settled(value));
                }
            }
            return;
        case TupleExpr:
        {
            const std::vector<SyntaxNodeView> elements = target.nodes();
            const TypePtr stripped = stripReferences(value);
            for (size_t index = 0; index < elements.size(); ++index)
            {
                const bool tuple = stripped && stripped->kind == TypeKind::Tuple && index < stripped->arguments.size();
                destructure(elements[index], tuple ? stripped->arguments[index] : unknownType());
            }
            return;
        }
        case CallExpr:
            destructureVariant(target, value);
            return;
        case CompoundLiteral:
            for (const SyntaxNodeView& element : target.nodes())
            {
                if (element.kind() != LiteralElement)
                {
                    continue;
                }
                const std::vector<SyntaxNodeView> values = element.nodes();
                const std::optional<SyntaxToken> label = element.token(Identifier);
                const std::optional<SyntaxToken> fieldName =
                    label ? label : (values.empty() ? std::nullopt : values.front().token(Identifier));
                const TypePtr fieldType = fieldName ? fieldOf(value, *fieldName, false) : unknownType();
                if (!values.empty())
                {
                    destructure(values.front(), fieldType);
                }
            }
            return;
        default:
            return;
        }
    }

    void destructureVariant(const SyntaxNodeView& target, const TypePtr& value)
    {
        const std::vector<SyntaxNodeView> parts = target.nodes();
        const SyntaxNodeView arguments = target.node(ArgList);
        if (parts.empty() || parts.front().kind() != NameExpr || !parts.front().token(Identifier))
        {
            return;
        }
        const std::string variant = nameKey(parts.front().token(Identifier)->text);
        const TypePtr stripped = stripReferences(value);
        std::vector<SyntaxNodeView> values = arguments ? arguments.nodes() : std::vector<SyntaxNodeView>();
        if (stripped && stripped->kind == TypeKind::Optional && variant == "Есть")
        {
            reportNode(310, target,
                say("образец привязки может не подойти: не разобрано `Ничего`",
                    "a binding pattern may fail to match: `Ничего` is not handled"));
            if (!values.empty())
            {
                destructure(values.front(), stripped->inner);
            }
            return;
        }
        if (stripped && stripped->kind == TypeKind::Named && stripped->decl->kind == DeclKind::Enum
            && stripped->decl->variants.size() > 1)
        {
            for (const VariantDecl& other : stripped->decl->variants)
            {
                if (other.key != variant)
                {
                    reportNode(310, target,
                        say("образец привязки может не подойти: не разобрано `",
                            "a binding pattern may fail to match: `")
                            + other.display + say("`", "` is not handled"));
                    break;
                }
            }
        }
        for (const SyntaxNodeView& element : values)
        {
            destructure(element, unknownType());
        }
    }

    bool isCallExpression(const SyntaxNodeView& node) const
    {
        if (node.kind() == CallExpr)
        {
            return true;
        }
        if (node.kind() == PrefixExpr && (node.hasToken(KwTry) || node.hasToken(KwUnsafe)))
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            return !parts.empty() && isCallExpression(parts.front());
        }
        return false;
    }

    void checkExpressionStatement(const SyntaxNodeView& statement)
    {
        for (const SyntaxNodeView& child : statement.nodes())
        {
            if (child.kind() == MatchExpr)
            {
                discarded.insert(child.offset());
            }
            const TypePtr type = infer(child, unknownType());
            if (child.kind() != MatchExpr)
            {
                expectConsumed(child, type);
            }
        }
    }

    void expectConsumed(const SyntaxNodeView& node, const TypePtr& type)
    {
        if (!isKnown(type) || type->kind == TypeKind::Void || type->kind == TypeKind::Never || openComptime > 0)
        {
            return;
        }
        const std::string hint = isResultType(type)
            ? say(": его разбирает `выбор`, пробрасывает `попытка` или отбрасывает `_ =`",
                  ": handle it with `выбор`, propagate it with `попытка` or discard it with `_ =`")
            : say(": его отбрасывают явно — `_ =`", ": discard it explicitly with `_ =`");
        reportNode(306, node,
            say("значение типа `", "value of type `") + show(type) + say("` отброшено", "` is discarded") + hint);
    }

    void checkDefer(const SyntaxNodeView& statement)
    {
        for (const SyntaxNodeView& child : statement.nodes())
        {
            if (child.kind() == Block)
            {
                checkBlock(child);
            }
            else if (isExpressionKind(child))
            {
                expectConsumed(child, infer(child, unknownType()));
            }
            else
            {
                checkStatement(child);
            }
        }
    }

    static bool mutatesSelf(const SyntaxNodeView& signature)
    {
        const SyntaxNodeView list = signature.node(ParamList);
        if (!list)
        {
            return false;
        }
        const std::vector<SyntaxNodeView> parameters = list.nodes();
        return std::any_of(parameters.begin(), parameters.end(), [](const SyntaxNodeView& parameter)
        { return parameter.hasToken(KwSelf) && parameter.hasToken(Amp) && parameter.hasToken(KwMut); });
    }

    TypePtr seen(const SyntaxNodeView& node) const
    {
        const auto found = inferredTypes.find(nodeKey(node));
        return found != inferredTypes.end() ? refined(found->second) : unknownType();
    }

    bool mutablePlace(const SyntaxNodeView& node) const
    {
        const TypePtr type = seen(node);
        const std::vector<SyntaxNodeView> parts = node.nodes();
        switch (node.kind())
        {
        case NameExpr:
        {
            if (node.hasToken(KwSelf))
            {
                return selfMutable;
            }
            const std::optional<SyntaxToken> name = node.token(Identifier);
            const LocalInfo* found = name ? local(nameKey(name->text)) : nullptr;
            if (found == nullptr)
            {
                return !name || declarations.lookup(&module, nameKey(name->text)) == nullptr;
            }
            const TypePtr held = refined(found->type);
            if (held && held->kind == TypeKind::Reference)
            {
                return held->mutableAccess;
            }
            return found->mutableBinding || (held && held->kind == TypeKind::Slice && held->mutableAccess)
                || !isKnown(held);
        }
        case FieldExpr:
        {
            if (parts.empty())
            {
                return true;
            }
            const TypePtr object = seen(parts.front());
            if (object->kind == TypeKind::Reference)
            {
                return object->mutableAccess;
            }
            return object->kind == TypeKind::Pointer || mutablePlace(parts.front());
        }
        case IndexExpr:
        {
            if (parts.empty())
            {
                return true;
            }
            const TypePtr base = seen(parts.front());
            const TypePtr sequence = stripReferences(base);
            if (sequence && sequence->kind == TypeKind::Slice)
            {
                return sequence->mutableAccess;
            }
            return base->kind == TypeKind::Reference ? base->mutableAccess : mutablePlace(parts.front());
        }
        case ParenExpr:
            return parts.empty() || mutablePlace(parts.front());
        case PrefixExpr:
        {
            if (parts.empty())
            {
                return true;
            }
            const TypePtr operand = seen(parts.front());
            if (node.hasToken(Star))
            {
                return operand->kind != TypeKind::Reference || operand->mutableAccess;
            }
            return mutablePlace(parts.front());
        }
        default:
            return type->kind != TypeKind::Reference || type->mutableAccess;
        }
    }

    void expectMutable(const SyntaxNodeView& place, const std::string& action)
    {
        if (openComptime > 0 || mutablePlace(place))
        {
            return;
        }
        SyntaxNodeView root = place;
        while (!root.nodes().empty() && root.kind() != NameExpr)
        {
            root = root.nodes().front();
        }
        const std::optional<SyntaxToken> name = root.token(Identifier);
        const std::string subject = name ? normalizedName(name->text) : text(place);
        reportNode(330, place,
            say("`", "`") + subject + say("` неизменяема, а ", "` is immutable, but ") + action
                + say(": объявите `изм` или возьмите `&изм`", ": declare it with `изм` or take `&изм`"));
    }

    void checkDiscard(const SyntaxNodeView& statement)
    {
        const std::vector<SyntaxNodeView> parts = statement.nodes();
        const std::optional<SyntaxToken> underscore = statement.token(Underscore);
        if (parts.empty() || !underscore)
        {
            return;
        }
        if (parts.front().kind() == MatchExpr)
        {
            discarded.insert(parts.front().offset());
        }
        const TypePtr type = infer(parts.front(), unknownType());
        if (!type || type->kind != TypeKind::Void)
        {
            return;
        }
        std::string callee;
        if (parts.front().kind() == CallExpr && !parts.front().nodes().empty())
        {
            callee = text(parts.front().nodes().front());
        }
        report(307, underscore->offset, static_cast<uint32_t>(underscore->text.size()),
            callee.empty() ? say("отбрасывать нечего: значение имеет тип `пусто`",
                                 "nothing to discard: the value has type `пусто`")
                           : say("отбрасывать нечего: `", "nothing to discard: `") + callee
                    + say("` возвращает `пусто`", "` returns `пусто`"));
    }

    void checkReturn(const SyntaxNodeView& statement)
    {
        const std::vector<SyntaxNodeView> parts = statement.nodes();
        if (functions.empty())
        {
            return;
        }
        const FunctionScope& function = functions.back();
        const std::string note =
            function.resultNode ? say("тип результата объявлен здесь", "the result type is declared here") : "";
        if (parts.empty())
        {
            if (concrete(function.result) && function.result->kind != TypeKind::Void)
            {
                expectCompatible(builtinType("пусто"), function.result, statement, function.resultNode, note);
            }
            return;
        }
        const TypePtr value = infer(parts.front(), function.result);
        if (!isKnown(function.result) && !functions.back().returned && isKnown(value) && value->kind != TypeKind::Never)
        {
            functions.back().returned = settled(value);
        }
        expectCompatible(value, function.result, parts.front(), function.resultNode, note);
    }

    static bool opaque(const TypePtr& type)
    {
        return !type || type->kind == TypeKind::Unknown || type->kind == TypeKind::Meta;
    }

    static bool containsOpaque(const TypePtr& type)
    {
        if (opaque(type))
        {
            return true;
        }
        if (type->inner && containsOpaque(type->inner))
        {
            return true;
        }
        return std::any_of(type->arguments.begin(), type->arguments.end(), containsOpaque);
    }

    static bool containsParameter(const TypePtr& type)
    {
        if (!type)
        {
            return false;
        }
        if (type->kind == TypeKind::Parameter)
        {
            return true;
        }
        if (type->inner && containsParameter(type->inner))
        {
            return true;
        }
        return std::any_of(type->arguments.begin(), type->arguments.end(), containsParameter);
    }

    static bool structural(const TypePtr& type)
    {
        switch (type->kind)
        {
        case TypeKind::Bool:
        case TypeKind::Char:
        case TypeKind::Str:
        case TypeKind::Integer:
        case TypeKind::Float:
        case TypeKind::LiteralInteger:
        case TypeKind::LiteralFloat:
        case TypeKind::Optional:
        case TypeKind::Slice:
        case TypeKind::Array:
        case TypeKind::Tuple:
        case TypeKind::Function:
        case TypeKind::Vector:
        case TypeKind::Pointer:
        case TypeKind::Void:
            return true;
        case TypeKind::Named:
            return type->builtin.empty();
        default:
            return false;
        }
    }

    static bool sameLength(const TypePtr& left, const TypePtr& right)
    {
        const auto digits = [](const std::string& text)
        { return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }); };
        return !(digits(left->builtin) && digits(right->builtin)) || left->builtin == right->builtin;
    }

    static bool arityFits(const TypePtr& actual, const TypePtr& expected)
    {
        const size_t given = actual->arguments.size();
        const size_t wanted = expected->arguments.size();
        if (expected->variadic)
        {
            return given >= wanted || actual->variadic;
        }
        if (actual->variadic)
        {
            return given <= wanted;
        }
        return given == wanted;
    }

    bool compatibleAll(const std::vector<TypePtr>& given, const std::vector<TypePtr>& wanted) const
    {
        for (size_t index = 0; index < given.size() && index < wanted.size(); ++index)
        {
            if (!compatible(given[index], wanted[index]))
            {
                return false;
            }
        }
        return true;
    }

    bool compatible(const TypePtr& given, const TypePtr& wanted) const
    {
        const TypePtr actual = refined(given);
        const TypePtr expected = refined(wanted);
        if (opaque(actual) || opaque(expected) || actual->kind == TypeKind::Never)
        {
            return true;
        }
        if (openComptime > 0 && (containsParameter(actual) || containsParameter(expected)))
        {
            return true;
        }
        if (actual->kind == TypeKind::Reference && expected->kind == TypeKind::Reference)
        {
            return compatible(actual->inner, expected->inner);
        }
        if (actual->kind == TypeKind::Reference || expected->kind == TypeKind::Reference)
        {
            return compatible(stripReferences(actual), stripReferences(expected));
        }
        const bool actualParameter = actual->kind == TypeKind::Parameter;
        const bool expectedParameter = expected->kind == TypeKind::Parameter;
        if (actualParameter && expectedParameter)
        {
            return actual->builtin == expected->builtin && actual->placeholder == expected->placeholder;
        }
        if (expected->kind == TypeKind::Named && expected->builtin == DYN_MARK)
        {
            return true;
        }
        const bool wrappable =
            actual->kind == TypeKind::LiteralInteger || actual->kind == TypeKind::LiteralFloat || actualParameter;
        if (wrappable && expected->kind == TypeKind::Optional)
        {
            return compatible(actual, expected->inner);
        }
        if (actualParameter || expectedParameter)
        {
            return containsOpaque(actualParameter ? expected : actual);
        }
        if (expected->kind == TypeKind::Never)
        {
            return false;
        }
        if (actual->kind == TypeKind::LiteralInteger)
        {
            return expected->kind == TypeKind::Integer || expected->kind == TypeKind::Float
                || expected->kind == TypeKind::LiteralInteger || !structural(expected);
        }
        if (actual->kind == TypeKind::LiteralFloat)
        {
            return expected->kind == TypeKind::Float || expected->kind == TypeKind::LiteralFloat
                || !structural(expected);
        }
        if (actual->kind != expected->kind)
        {
            if (actual->kind == TypeKind::Array && expected->kind == TypeKind::Slice)
            {
                return compatible(actual->inner, expected->inner);
            }
            if (expected->kind == TypeKind::Optional)
            {
                return compatible(actual, expected->inner);
            }
            return !(structural(actual) && structural(expected));
        }
        switch (actual->kind)
        {
        case TypeKind::Bool:
        case TypeKind::Char:
        case TypeKind::Str:
        case TypeKind::Integer:
        case TypeKind::Float:
            return actual->builtin == expected->builtin;
        case TypeKind::Optional:
        case TypeKind::Slice:
        case TypeKind::Pointer:
            return compatible(actual->inner, expected->inner);
        case TypeKind::Array:
        case TypeKind::Vector:
            return sameLength(actual, expected) && compatible(actual->inner, expected->inner);
        case TypeKind::Tuple:
            return actual->arguments.size() == expected->arguments.size()
                && compatibleAll(actual->arguments, expected->arguments);
        case TypeKind::Function:
            return arityFits(actual, expected) && compatibleAll(actual->arguments, expected->arguments)
                && compatible(actual->inner, expected->inner);
        case TypeKind::Named:
            if (!actual->builtin.empty() || !expected->builtin.empty() || actual->decl != expected->decl)
            {
                return !(structural(actual) && structural(expected));
            }
            return compatibleAll(actual->arguments, expected->arguments);
        default:
            return true;
        }
    }

    void requireCompatible(const TypePtr& actual, const TypePtr& expected, const SyntaxNodeView& node)
    {
        if (!compatible(actual, expected))
        {
            reportMismatch(actual, expected, node, SyntaxNodeView(), {});
        }
    }

    void expectCompatible(const TypePtr& actual, const TypePtr& expected, const SyntaxNodeView& node,
        const SyntaxNodeView& declaredAt, std::string noteText = {})
    {
        noteExpected(node, expected);
        if (!compatible(actual, expected))
        {
            reportMismatch(actual, expected, node, declaredAt, std::move(noteText));
            return;
        }
        if (const std::optional<std::string> hint = implicitProblem(actual, expected))
        {
            const uint32_t length = static_cast<uint32_t>(text(node).size());
            reportNode(303, node,
                say("ожидался тип `", "expected type `") + show(refined(expected)) + say("`, а получен `", "`, found `")
                    + show(refined(actual)) + "`",
                {ReportNote{node.offset(), length, *hint}});
        }
    }

    static bool copiedThroughReference(const TypePtr& type)
    {
        if (!type)
        {
            return true;
        }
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

    std::optional<std::string> implicitProblem(const TypePtr& given, const TypePtr& wanted) const
    {
        const TypePtr actual = refined(given);
        TypePtr expected = refined(wanted);
        if (openComptime > 0 || opaque(actual) || opaque(expected) || actual->kind == TypeKind::Never)
        {
            return std::nullopt;
        }
        while (expected->kind == TypeKind::Optional && actual->kind != TypeKind::Optional
            && !(actual->kind == TypeKind::Reference && actual->inner && actual->inner->kind == TypeKind::Optional))
        {
            expected = refined(expected->inner);
        }
        const bool actualReference = actual->kind == TypeKind::Reference;
        const bool expectedReference = expected->kind == TypeKind::Reference;
        const TypePtr from = actualReference ? refined(actual->inner) : actual;
        const TypePtr to = expectedReference ? refined(expected->inner) : expected;
        if (!from || !to || opaque(from) || opaque(to) || from->kind == TypeKind::Parameter
            || to->kind == TypeKind::Parameter)
        {
            return std::nullopt;
        }
        const bool callable = from->kind == TypeKind::Function && to->kind == TypeKind::Function;
        if (from->kind == TypeKind::Array && to->kind == TypeKind::Slice)
        {
            return say("массив в срез не превращается сам: напишите `x[..]`",
                "an array does not become a slice implicitly: write `x[..]`");
        }
        if (from->kind == TypeKind::Slice && to->kind == TypeKind::Slice && to->mutableAccess && !from->mutableAccess)
        {
            return say("срез для чтения не становится `[]изм`: берите срез изменяемого массива",
                "a read slice does not become `[]изм`: slice a mutable array");
        }
        if (actualReference && expectedReference)
        {
            if (expected->mutableAccess && !actual->mutableAccess && !callable)
            {
                return say("ссылка для чтения не становится изменяемой: напишите `&изм`",
                    "a shared reference does not become mutable: write `&изм`");
            }
            return std::nullopt;
        }
        if (actualReference && expected->kind != TypeKind::Pointer && !copiedThroughReference(from))
        {
            return say("значение из ссылки копируют явно: `*ссылка`",
                "copy the value out of a reference explicitly: `*reference`");
        }
        if (expectedReference && !actualReference && !callable)
        {
            return say("ссылку берут явно: `&значение`", "take the reference explicitly: `&value`");
        }
        return std::nullopt;
    }

    void reportMismatch(const TypePtr& actual, const TypePtr& expected, const SyntaxNodeView& node,
        const SyntaxNodeView& declaredAt, std::string noteText)
    {
        if (compatible(actual, expected))
        {
            return;
        }
        std::vector<ReportNote> notes;
        if (declaredAt && !noteText.empty())
        {
            const uint32_t length = static_cast<uint32_t>(text(declaredAt).size());
            notes.push_back(ReportNote{declaredAt.offset(), length, std::move(noteText)});
        }
        reportNode(303, node,
            say("ожидался тип `", "expected type `") + show(expected) + say("`, а получен `", "`, found `")
                + show(actual) + "`",
            std::move(notes));
    }

    bool referencesRuntimeLocals(const SyntaxNodeView& node) const
    {
        if (node.kind() == NameExpr)
        {
            const std::optional<SyntaxToken> name = node.token(Identifier);
            const LocalInfo* found = name ? local(nameKey(name->text)) : nullptr;
            return node.hasToken(KwSelf) || (found != nullptr && !(found->type && found->type->kind == TypeKind::Meta));
        }
        for (const SyntaxNodeView& child : node.nodes())
        {
            if (referencesRuntimeLocals(child))
            {
                return true;
            }
        }
        return false;
    }

    bool referencesLocals(const SyntaxNodeView& node) const
    {
        if (node.kind() == NameExpr)
        {
            const std::optional<SyntaxToken> name = node.token(Identifier);
            return node.hasToken(KwSelf) || (name && local(nameKey(name->text)) != nullptr);
        }
        for (const SyntaxNodeView& child : node.nodes())
        {
            if (referencesLocals(child))
            {
                return true;
            }
        }
        return false;
    }

    std::optional<bool> comptimeDecision(const SyntaxNodeView& statement)
    {
        const SyntaxNodeView condition = statement.child(0);
        if (!statement.hasToken(KwComptime) || !evaluator || !condition)
        {
            return std::nullopt;
        }
        std::vector<std::pair<std::string, TypePtr>> bound;
        if (referencesLocals(condition))
        {
            if (instanceBindings == nullptr || referencesRuntimeLocals(condition))
            {
                return std::nullopt;
            }
            bound.assign(instanceBindings->begin(), instanceBindings->end());
        }
        const std::optional<bool> decided = evaluator->evaluateCondition(condition, module, bound);
        reportExhaustion(condition);
        return decided;
    }

    void checkIf(const SyntaxNodeView& statement)
    {
        if (const std::optional<bool> decided = comptimeDecision(statement))
        {
            decisions[statement.offset()] = *decided;
            if (facts != nullptr)
            {
                facts->decisions[nodeKey(statement)] = *decided;
            }
            expectCondition(statement.child(0));
            const SyntaxNodeView chosen = *decided ? statement.child(1) : statement.child(2);
            if (chosen && chosen.kind() == IfStmt)
            {
                checkIf(chosen);
            }
            else if (chosen)
            {
                checkBlock(chosen);
            }
            return;
        }
        const bool comptime = statement.hasToken(KwComptime);
        const std::optional<std::pair<std::string, TypePtr>> refinement =
            comptime ? equalityRefinement(statement.child(0)) : std::nullopt;
        scopes.emplace_back();
        bool thenDone = false;
        for (const SyntaxNodeView& child : statement.nodes())
        {
            if (child.kind() == Block)
            {
                const bool refined = !thenDone && refinement;
                const bool open = comptime && !refined;
                if (refined)
                {
                    refinements[refinement->first] = refinement->second;
                }
                openComptime += open ? 1 : 0;
                checkBlock(child);
                openComptime -= open ? 1 : 0;
                if (refined)
                {
                    refinements.erase(refinement->first);
                }
                if (!thenDone)
                {
                    thenDone = true;
                    scopes.pop_back();
                    scopes.emplace_back();
                }
            }
            else if (child.kind() == IfStmt)
            {
                openComptime += comptime ? 1 : 0;
                checkIf(child);
                openComptime -= comptime ? 1 : 0;
            }
            else
            {
                expectCondition(child);
            }
        }
        scopes.pop_back();
    }

    std::optional<std::pair<std::string, TypePtr>> equalityRefinement(const SyntaxNodeView& condition)
    {
        if (!condition || condition.kind() != ComparisonExpr || !condition.hasToken(EqEq))
        {
            return std::nullopt;
        }
        const std::vector<SyntaxNodeView> sides = condition.nodes();
        if (sides.size() != 2)
        {
            return std::nullopt;
        }
        for (size_t index = 0; index < 2; ++index)
        {
            const SyntaxNodeView& name = sides[index];
            const std::optional<SyntaxToken> identifier =
                name.kind() == NameExpr ? name.token(Identifier) : std::nullopt;
            const LocalInfo* found = identifier ? local(nameKey(identifier->text)) : nullptr;
            if (found == nullptr || !found->type || found->type->kind != TypeKind::Meta || !found->type->inner
                || found->type->inner->kind != TypeKind::Parameter)
            {
                continue;
            }
            const TypePtr type = resolveType(sides[1 - index], typeContext);
            if (isKnown(type))
            {
                return std::make_pair(found->type->inner->builtin, type);
            }
        }
        return std::nullopt;
    }

    TypePtr refined(const TypePtr& type) const
    {
        if (type && type->kind == TypeKind::Parameter)
        {
            if (const auto found = refinements.find(type->builtin); found != refinements.end())
            {
                return found->second;
            }
        }
        return type;
    }

    void checkLoop(const SyntaxNodeView& statement)
    {
        scopes.emplace_back();
        const bool iteration = statement.hasToken(KwIn);
        bool afterIn = false;
        SyntaxNodeView pattern;
        statement.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterIn = afterIn || token->kind == KwIn;
                return;
            }
            if (child.kind() == Block)
            {
                checkBlock(child);
            }
            else if (iteration && !afterIn)
            {
                pattern = child;
            }
            else if (iteration)
            {
                const TypePtr source = infer(child, unknownType());
                const bool mutableLoop = statement.hasToken(KwMut);
                const TypePtr sequence = stripReferences(source);
                if (mutableLoop && sequence && (sequence->kind == TypeKind::Slice || sequence->kind == TypeKind::Array))
                {
                    const bool writable =
                        sequence->kind == TypeKind::Slice ? sequence->mutableAccess : mutablePlace(child);
                    if (!writable)
                    {
                        reportNode(330, child,
                            say("`цикл изм` изменяет элементы, а `", "`цикл изм` mutates elements, but `") + text(child)
                                + say("` только для чтения", "` is read-only"));
                    }
                }
                const TypePtr element = iterationElement(source, child, mutableLoop);
                if (pattern)
                {
                    bindPattern(pattern, element, mutableLoop);
                }
            }
            else
            {
                expectCondition(child);
            }
        });
        scopes.pop_back();
    }

    TypePtr iterationElement(const TypePtr& source, const SyntaxNodeView& node, bool mutableLoop)
    {
        TypePtr iterated = refined(stripReferences(source));
        if (opaque(iterated) || iterated->kind == TypeKind::Slice || iterated->kind == TypeKind::Array
            || (iterated->kind == TypeKind::Named && iterated->decl->key == "Диапазон"))
        {
            return elementOf(source, mutableLoop);
        }
        if (!iterated || iterated->kind != TypeKind::Named)
        {
            reportNotIterable(iterated, node);
            return unknownType();
        }
        for (int step = 0; step < 2; ++step)
        {
            if (const FunctionInfo* next = inherentMethod(iterated, "след"))
            {
                const std::optional<CallFact> own = takeCall(node);
                const bool hidden = std::exchange(hiddenReceiver, true);
                const TypePtr result = callFunction(*next, node, {}, iterated, true, unknownType());
                hiddenReceiver = hidden;
                noteIteration(node, own);
                return result && result->kind == TypeKind::Optional ? result->inner : unknownType();
            }
            const FunctionInfo* iterator = inherentMethod(iterated, "итер");
            if (iterator == nullptr || step == 1)
            {
                break;
            }
            const std::optional<CallFact> own = takeCall(node);
            const bool hidden = std::exchange(hiddenReceiver, true);
            iterated = stripReferences(callFunction(*iterator, node, {}, iterated, true, unknownType()));
            hiddenReceiver = hidden;
            noteIteration(node, own);
            if (!iterated || iterated->kind != TypeKind::Named)
            {
                return unknownType();
            }
        }
        reportNotIterable(iterated, node);
        return unknownType();
    }

    std::optional<CallFact> takeCall(const SyntaxNodeView& node)
    {
        if (facts == nullptr)
        {
            return std::nullopt;
        }
        auto found = facts->calls.extract(nodeKey(node));
        return found ? std::optional<CallFact>(std::move(found.mapped())) : std::nullopt;
    }

    void noteIteration(const SyntaxNodeView& source, const std::optional<CallFact>& own)
    {
        if (const std::optional<CallFact> step = takeCall(source))
        {
            facts->iterations[nodeKey(source)].push_back(*step);
        }
        if (own)
        {
            noteCall(source, *own);
        }
    }

    void reportNotIterable(const TypePtr& type, const SyntaxNodeView& node)
    {
        if (!concrete(type))
        {
            return;
        }
        reportNode(323, node,
            say("значение типа `", "a value of type `") + show(type)
                + say("` не обходят циклом: у него нет `след` и `итер`, а встроенно обходятся только срезы, массивы и "
                      "диапазоны",
                    "` cannot be iterated: it has neither `след` nor `итер`, and only slices, arrays and ranges are "
                    "built in"));
    }

    TypePtr elementOf(const TypePtr& source, bool mutableLoop)
    {
        const TypePtr stripped = stripReferences(source);
        if (!stripped)
        {
            return unknownType();
        }
        if (stripped->kind == TypeKind::Slice || stripped->kind == TypeKind::Array)
        {
            return referenceTo(stripped->inner, mutableLoop);
        }
        if (stripped->kind == TypeKind::Named && stripped->decl->key == "Диапазон" && !stripped->arguments.empty())
        {
            return stripped->arguments.front();
        }
        return unknownType();
    }

    void bindPattern(const SyntaxNodeView& pattern, const TypePtr& type, bool mutableBinding = false)
    {
        if (facts != nullptr)
        {
            facts->patterns[nodeKey(pattern)] = refined(type);
        }
        switch (pattern.kind())
        {
        case PathPattern:
        {
            const std::vector<SyntaxToken> tokens = pattern.tokens();
            std::vector<SyntaxToken> path;
            for (const SyntaxToken& token : tokens)
            {
                if (token.kind == Identifier)
                {
                    path.push_back(token);
                }
            }
            if (path.size() == 1 && pattern.nodes().empty() && !startsUppercase(path.front().text))
            {
                bind(path.front(), settled(type), mutableBinding);
                return;
            }
            const TypePtr stripped = stripReferences(type);
            const std::string variant = path.empty() ? std::string() : nameKey(path.back().text);
            std::vector<TypePtr> payload;
            if (stripped && stripped->kind == TypeKind::Optional && variant == "Есть")
            {
                payload.push_back(stripped->inner);
            }
            else if (stripped && stripped->kind == TypeKind::Named && stripped->decl->kind == DeclKind::Enum)
            {
                payload = variantPayload(stripped, variant);
            }
            for (const SyntaxNodeView& part : pattern.nodes())
            {
                size_t index = 0;
                for (const SyntaxNodeView& argument : part.nodes())
                {
                    const std::optional<SyntaxToken> label = argument.token(Identifier);
                    const TypePtr element = argument.kind() == PatternField ? labelledType(stripped, variant, label)
                        : index < payload.size()                            ? payload[index]
                                                                            : unknownType();
                    ++index;
                    for (const SyntaxNodeView& inner : argument.nodes())
                    {
                        bindPattern(inner, element, mutableBinding);
                    }
                    if (argument.kind() == PatternField && argument.nodes().empty() && label)
                    {
                        bind(*label, settled(element), mutableBinding);
                    }
                }
            }
            return;
        }
        case BindingPattern:
            if (const std::optional<SyntaxToken> name = pattern.token(Identifier))
            {
                bind(*name, settled(type), mutableBinding || pattern.hasToken(KwMut));
            }
            return;
        case TuplePattern:
        {
            if (!pattern.hasToken(Comma))
            {
                for (const SyntaxNodeView& element : pattern.nodes())
                {
                    bindPattern(element, type, mutableBinding);
                }
                return;
            }
            const TypePtr stripped = stripReferences(type);
            size_t index = 0;
            for (const SyntaxNodeView& element : pattern.nodes())
            {
                const bool tuple = stripped && stripped->kind == TypeKind::Tuple && index < stripped->arguments.size();
                bindPattern(element, tuple ? stripped->arguments[index] : unknownType(), mutableBinding);
                ++index;
            }
            return;
        }
        case OrPattern:
            for (const SyntaxNodeView& alternative : pattern.nodes())
            {
                bindPattern(alternative, type, mutableBinding);
            }
            return;
        case LiteralPattern:
            checkLiteralPattern(pattern, stripReferences(type));
            return;
        default:
            return;
        }
    }

    void checkLiteralPattern(const SyntaxNodeView& pattern, const TypePtr& type)
    {
        const TypePtr target = literalTarget(type);
        if (!target || target->kind != TypeKind::Integer)
        {
            return;
        }
        bool negative = false;
        for (const SyntaxToken& token : pattern.tokens())
        {
            if (token.kind == Integer)
            {
                checkLiteralRange(token, target, negative);
            }
            negative = token.kind == Minus;
        }
    }

    TypePtr literalTarget(const TypePtr& type) const
    {
        TypePtr target = refined(stripReferences(type));
        while (target && (target->kind == TypeKind::Optional || target->kind == TypeKind::Vector))
        {
            target = refined(stripReferences(target->inner));
        }
        const bool decides = target
            && (target->kind == TypeKind::Integer || target->kind == TypeKind::Float
                || target->kind == TypeKind::Parameter);
        return decides ? target : nullptr;
    }

    void settleLiteral(const SyntaxNodeView& node, const TypePtr& type)
    {
        const auto found = pendingLiterals.find(nodeKey(node));
        const TypePtr target = literalTarget(type);
        if (found == pendingLiterals.end() || !target || literalDepth != 0)
        {
            return;
        }
        const size_t operands = found->second.operands;
        pendingLiterals.erase(found);
        settledLiterals.insert(nodeKey(node));
        if (target->kind == TypeKind::Integer)
        {
            checkLiteralValue(node, operands, target);
        }
    }

    void settlePendingLiterals()
    {
        for (const auto& [key, site] : pendingLiterals)
        {
            checkLiteralValue(site.node, site.operands, builtinType("ц64"));
            settledLiterals.insert(key);
        }
        pendingLiterals.clear();
    }

    static std::optional<std::pair<SyntaxToken, bool>> signedLiteral(const SyntaxNodeView& node, bool negative)
    {
        if (node.kind() == Literal && node.token(Integer))
        {
            return std::pair(*node.token(Integer), negative);
        }
        const bool minus = node.kind() == PrefixExpr && node.hasToken(Minus) && !negative;
        if ((node.kind() == ParenExpr || minus) && node.nodes().size() == 1)
        {
            return signedLiteral(node.nodes().front(), negative || minus);
        }
        return std::nullopt;
    }

    void checkLiteralValue(const SyntaxNodeView& node, size_t operands, const TypePtr& type)
    {
        const std::optional<IntegerRange> range = integerRange(type->builtin);
        if (!range || range->wide)
        {
            return;
        }
        if (operands == 0)
        {
            if (const auto single = signedLiteral(node, false))
            {
                checkLiteralRange(single->first, type, single->second);
                return;
            }
        }
        const Folded folded = operands == 0 ? foldLiteral(node) : foldLiteral(node, operands);
        const uint32_t end = operands == 0 ? node.end() : node.nodes()[operands - 1].end();
        const uint32_t length = end - node.offset();
        if (folded.error != FoldError::None)
        {
            report(305, node.offset(), length,
                say("выражение из литералов не вычисляется: ", "the literal expression cannot be evaluated: ")
                    + foldProblem(folded.error));
            return;
        }
        if (folded.value.fits(*range))
        {
            return;
        }
        report(305, node.offset(), length,
            say("значение выражения `", "the value `") + folded.value.text()
                + say("` не помещается в `", "` of the expression does not fit `") + type->builtin
                + say("`: допустимо от ", "`: the range is ") + range->minimumText + say(" до ", " to ")
                + range->maximumText);
    }

    std::string foldProblem(FoldError error) const
    {
        switch (error)
        {
        case FoldError::DivisionByZero:
            return say("деление на ноль", "division by zero");
        case FoldError::NegativeShift:
            return say("сдвиг на отрицательное число бит", "shift by a negative number of bits");
        default:
            return say("значение шире 128 бит", "the value is wider than 128 bits");
        }
    }

    TypePtr labelledType(const TypePtr& owner, const std::string& variant, const std::optional<SyntaxToken>& label)
    {
        if (!owner || owner->kind != TypeKind::Named || !label)
        {
            return unknownType();
        }
        const std::string key = nameKey(label->text);
        if (owner->decl->kind == DeclKind::Enum)
        {
            for (const VariantDecl& declared : owner->decl->variants)
            {
                const auto found = std::find(declared.labels.begin(), declared.labels.end(), key);
                if (declared.key == variant && found != declared.labels.end())
                {
                    return variantPayload(owner, variant)[static_cast<size_t>(found - declared.labels.begin())];
                }
            }
            return unknownType();
        }
        const TypePtr field = structField(owner, key);
        return field ? field : unknownType();
    }

    std::vector<TypePtr> variantPayload(const TypePtr& enumType, const std::string& variant)
    {
        for (const VariantDecl& declared : enumType->decl->variants)
        {
            if (declared.key != variant)
            {
                continue;
            }
            TypeContext context = contextFor(enumType);
            std::vector<TypePtr> payload;
            for (const SyntaxNodeView& node : declared.payload)
            {
                payload.push_back(resolveType(node, context));
            }
            return payload;
        }
        return {};
    }

    TypeContext contextFor(const TypePtr& named)
    {
        TypeContext context{named->decl->module, {}, named};
        for (size_t index = 0; index < named->decl->parameters.size(); ++index)
        {
            context.substitution[named->decl->parameters[index]] =
                index < named->arguments.size() ? named->arguments[index] : unknownType();
        }
        return context;
    }

    TypePtr fieldOf(const TypePtr& receiver, const SyntaxToken& member, bool checkAccess)
    {
        const TypePtr stripped = refined(stripReferences(receiver));
        if (!stripped)
        {
            return unknownType();
        }
        if (checkAccess && rigidParameter(stripped))
        {
            report(318, member.offset, static_cast<uint32_t>(member.text.size()),
                say("у `", "`") + show(stripped) + say("` нет поля `", "` has no field `") + normalizedName(member.text)
                    + say("`: поля параметра типа неизвестны до подстановки, доступны только методы ограничения",
                        "`: fields of a type parameter are unknown before substitution, only bound methods are "
                        "available"));
            return unknownType();
        }
        const std::string key = nameKey(member.text);
        if (stripped->kind == TypeKind::Vector)
        {
            return stripped->inner;
        }
        if ((stripped->kind == TypeKind::Slice || stripped->kind == TypeKind::Array) && key == "длина")
        {
            return builtinType("разм");
        }
        if (stripped->kind == TypeKind::Tuple && !member.text.empty()
            && std::all_of(member.text.begin(), member.text.end(), [](char c) { return c >= '0' && c <= '9'; }))
        {
            const size_t index = static_cast<size_t>(std::stoul(std::string(member.text)));
            if (index < stripped->arguments.size())
            {
                return stripped->arguments[index];
            }
        }
        if (stripped->kind != TypeKind::Named || stripped->decl->kind != DeclKind::Struct)
        {
            reportMissingField(stripped, member, checkAccess);
            return unknownType();
        }
        for (const FieldDecl& field : stripped->decl->fields)
        {
            if (field.key != key)
            {
                continue;
            }
            if (checkAccess && !field.open && stripped->decl->module != &module)
            {
                report(205, member.offset, static_cast<uint32_t>(member.text.size()),
                    say("поле `", "field `") + field.display + say("` типа `", "` of type `") + stripped->decl->display
                        + say("` закрыто: оно объявлено без `откр` в другом модуле",
                            "` is private: it is declared without `откр` in another module"));
            }
            return resolveType(field.type, contextFor(stripped));
        }
        if (const TypePtr inner = unwrapUnique(stripped))
        {
            return fieldOf(inner, member, checkAccess);
        }
        reportMissingField(stripped, member, checkAccess);
        return unknownType();
    }

    const FunctionInfo* inherentMethod(const TypePtr& owner, const std::string& key) const
    {
        if (!owner)
        {
            return nullptr;
        }
        if (owner->kind == TypeKind::Named)
        {
            return declarations.method(owner->decl, "", key);
        }
        return owner->builtin.empty() ? nullptr : declarations.method(nullptr, owner->builtin, key);
    }

    void reportMissingField(const TypePtr& owner, const SyntaxToken& member, bool checkAccess)
    {
        const std::string key = nameKey(member.text);
        if (!checkAccess || !concrete(owner) || inherentMethod(owner, key) != nullptr || traitMethod(owner, key))
        {
            return;
        }
        report(320, member.offset, static_cast<uint32_t>(member.text.size()),
            say("у типа `", "type `") + show(owner) + say("` нет поля `", "` has no field `")
                + normalizedName(member.text) + "`");
    }

    void reportMissingMethod(const TypePtr& owner, const SyntaxToken& member)
    {
        if (!concrete(owner))
        {
            return;
        }
        report(320, member.offset, static_cast<uint32_t>(member.text.size()),
            say("у типа `", "type `") + show(owner) + say("` нет метода `", "` has no method `")
                + normalizedName(member.text) + "`");
    }

    void reportMissingTrait(
        const TypePtr& owner, std::string_view sign, std::string_view trait, const SyntaxNodeView& node)
    {
        if (!concrete(owner))
        {
            return;
        }
        reportNode(321, node,
            say("у типа `", "type `") + show(owner) + say("` нет оператора `", "` has no operator `")
                + std::string(sign) + say("`: он не реализует типаж `", "`: it does not implement trait `")
                + std::string(trait) + "`");
    }

    void reportArity(const SyntaxNodeView& call, const std::string& callee, size_t wanted, size_t given, bool atLeast)
    {
        reportNode(324, call,
            say("у `", "`") + callee + say("` параметров: ", "` takes ")
                + (atLeast ? say("не меньше ", "at least ") : std::string()) + std::to_string(wanted)
                + say(", а аргументов: ", " argument(s), but ") + std::to_string(given) + say("", " were passed"));
    }

    Denoted denote(const SyntaxNodeView& node)
    {
        const Denoted denoted = denoteExpression(node);
        if (denoted.kind == Denotes::Value && denoted.type)
        {
            inferredTypes[nodeKey(node)] = denoted.type;
        }
        if (facts != nullptr && denoted.kind == Denotes::Value && denoted.type)
        {
            facts->types[nodeKey(node)] = refined(denoted.type);
        }
        if (denoted.kind == Denotes::Module)
        {
            noteName(node, NameFact{NameKind::Module, 0, nullptr, denoted.module, {}, {}, {}});
        }
        else if (denoted.kind == Denotes::Type)
        {
            noteName(node, NameFact{NameKind::Type, 0, nullptr, nullptr, {}, denoted.type, {}});
        }
        else if (denoted.kind == Denotes::Function && denoted.function != nullptr)
        {
            noteName(node, NameFact{NameKind::Function, 0, denoted.function, nullptr, {}, denoted.type, {}});
        }
        return denoted;
    }

    Denoted denoteExpression(const SyntaxNodeView& node)
    {
        if (node.kind() == NameExpr)
        {
            if (node.hasToken(KwSelf))
            {
                noteName(node, NameFact{NameKind::Self, 0, nullptr, nullptr, {}, {}, {}});
                return Denoted{Denotes::Value, selfValueType(), nullptr, nullptr};
            }
            if (node.hasToken(KwSelfType))
            {
                return Denoted{
                    Denotes::Type, typeContext.selfType ? typeContext.selfType : unknownType(), nullptr, nullptr};
            }
            const std::optional<SyntaxToken> name = node.token(Identifier);
            if (!name)
            {
                return Denoted{Denotes::Value, unknownType(), nullptr, nullptr};
            }
            const std::string key = nameKey(name->text);
            if (const LocalInfo* found = local(key))
            {
                if (found->type && found->type->kind == TypeKind::Meta)
                {
                    return Denoted{Denotes::Type, found->type->inner, nullptr, nullptr};
                }
                noteName(node, NameFact{NameKind::Local, found->declared, nullptr, nullptr, {}, {}, {}});
                return Denoted{Denotes::Value, found->type, nullptr, nullptr};
            }
            if (const Entry* entry = declarations.lookup(&module, key))
            {
                switch (entry->kind)
                {
                case EntryKind::Type:
                    return Denoted{Denotes::Type,
                        namedType(entry->type, std::vector<TypePtr>(entry->type->parameters.size(), unknownType())),
                        nullptr, nullptr};
                case EntryKind::Function:
                    return Denoted{Denotes::Function, unknownType(), nullptr, entry->function};
                case EntryKind::Module:
                    return Denoted{Denotes::Module, unknownType(), entry->target, nullptr};
                case EntryKind::Header:
                    return Denoted{Denotes::Header, unknownType(), nullptr, nullptr};
                case EntryKind::Const:
                    noteName(node, NameFact{NameKind::Constant, 0, nullptr, &module, entry->constant, {}, key});
                    return Denoted{Denotes::Value, constType(entry->constant, &module), nullptr, nullptr};
                }
            }
            const TypePtr builtin = builtinType(key);
            if (builtin->kind != TypeKind::Unknown || key == "тип")
            {
                return Denoted{Denotes::Type, builtin, nullptr, nullptr};
            }
            return Denoted{Denotes::Value, unknownType(), nullptr, nullptr};
        }
        if (node.kind() == FieldExpr)
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            const std::optional<SyntaxToken> member = node.token(Identifier);
            if (parts.empty() || !member)
            {
                return Denoted{Denotes::Value, unknownType(), nullptr, nullptr};
            }
            const Denoted receiver = denote(parts.front());
            const std::string key = nameKey(member->text);
            if (receiver.kind == Denotes::Module && receiver.module != nullptr)
            {
                const Entry* entry = declarations.lookup(receiver.module, key);
                if (entry == nullptr)
                {
                    return Denoted{Denotes::Value, unknownType(), nullptr, nullptr};
                }
                switch (entry->kind)
                {
                case EntryKind::Type:
                    return Denoted{Denotes::Type,
                        namedType(entry->type, std::vector<TypePtr>(entry->type->parameters.size(), unknownType())),
                        nullptr, nullptr};
                case EntryKind::Function:
                    return Denoted{Denotes::Function, unknownType(), nullptr, entry->function};
                case EntryKind::Const:
                    noteName(node, NameFact{NameKind::Constant, 0, nullptr, receiver.module, entry->constant, {}, key});
                    return Denoted{Denotes::Value, constType(entry->constant, receiver.module), nullptr, nullptr};
                default:
                    return Denoted{Denotes::Value, unknownType(), nullptr, nullptr};
                }
            }
            if (receiver.kind == Denotes::Type)
            {
                const TypePtr owner = receiver.type;
                if (owner && owner->kind == TypeKind::Named && owner->decl->kind == DeclKind::Enum)
                {
                    for (const VariantDecl& variant : owner->decl->variants)
                    {
                        if (variant.key == key)
                        {
                            noteName(node, NameFact{NameKind::Variant, 0, nullptr, nullptr, {}, owner, key});
                            return Denoted{Denotes::Value, owner, nullptr, nullptr};
                        }
                    }
                }
                const FunctionInfo* method = owner && owner->kind == TypeKind::Named
                    ? declarations.method(owner->decl, "", key)
                    : (owner ? declarations.method(nullptr, owner->builtin, key) : nullptr);
                if (method != nullptr)
                {
                    Denoted denoted{Denotes::Function, owner, nullptr, method};
                    return denoted;
                }
                if (owner && owner->kind == TypeKind::Named && owner->builtin.empty() && openComptime == 0)
                {
                    report(320, member->offset, static_cast<uint32_t>(member->text.size()),
                        say("у типа `", "type `") + show(owner)
                            + say("` нет варианта или функции `", "` has no variant or function `")
                            + normalizedName(member->text) + "`");
                }
                return Denoted{Denotes::Value, unknownType(), nullptr, nullptr};
            }
            if (receiver.kind != Denotes::Value)
            {
                return Denoted{Denotes::Value, unknownType(), nullptr, nullptr};
            }
            return Denoted{Denotes::Value, fieldOf(receiver.type, *member, true), nullptr, nullptr};
        }
        if (node.kind() == CallExpr)
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            if (!parts.empty())
            {
                const Denoted callee = denote(parts.front());
                if (callee.kind == Denotes::Type)
                {
                    return Denoted{Denotes::Type, resolveGeneric(node, typeContext), nullptr, nullptr};
                }
            }
        }
        return Denoted{Denotes::Value, infer(node, unknownType()), nullptr, nullptr};
    }

    TypePtr constType(const SyntaxNodeView& constant, SourceModule* owner)
    {
        std::vector<SyntaxNodeView> parts;
        for (const SyntaxNodeView& child : constant.nodes())
        {
            if (child.kind() != Attribute)
            {
                parts.push_back(child);
            }
        }
        if (constant.hasToken(Colon) && !parts.empty())
        {
            return resolveType(parts.front(), TypeContext{owner, {}, nullptr});
        }
        if (!parts.empty() && parts.back().kind() == Literal)
        {
            return literalType(parts.back(), unknownType());
        }
        if (parts.empty())
        {
            return unknownType();
        }
        const std::pair<const SourceModule*, uint32_t> key{owner, constant.offset()};
        if (const auto cached = constantTypes.find(key); cached != constantTypes.end())
        {
            return cached->second;
        }
        if (owner != &module)
        {
            const TypePtr type = checkerFor(owner)->constType(constant, owner);
            constantTypes[key] = type;
            return type;
        }
        if (!aliasesInProgress.insert(key).second)
        {
            return unknownType();
        }
        const TypePtr aliased = resolveType(parts.back(), TypeContext{owner, {}, nullptr, {}});
        TypePtr type = unknownType();
        if (aliased->kind == TypeKind::Unknown)
        {
            std::vector<std::map<std::string, LocalInfo>> savedScopes(1);
            std::swap(savedScopes, scopes);
            std::vector<Report> savedReports;
            std::swap(savedReports, reports);
            std::set<std::pair<uint16_t, uint32_t>> savedReported;
            std::swap(savedReported, reported);
            const TypeContext savedContext = typeContext;
            typeContext = TypeContext{owner, {}, nullptr, {}};
            const int savedOpen = openComptime;
            openComptime = 0;
            std::map<NodeKey, LiteralSite> savedPending = pendingLiterals;
            type = settled(infer(parts.back(), unknownType()));
            pendingLiterals = std::move(savedPending);
            openComptime = savedOpen;
            typeContext = savedContext;
            std::swap(savedReported, reported);
            std::swap(savedReports, reports);
            std::swap(savedScopes, scopes);
        }
        aliasesInProgress.erase(key);
        constantTypes[key] = type;
        return type;
    }

    TypePtr infer(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const bool literal = literalDepth == 0 && literalExpression(node);
        if (literal)
        {
            if (!settledLiterals.contains(nodeKey(node)))
            {
                pendingLiterals.insert_or_assign(nodeKey(node), LiteralSite{node, 0});
            }
            ++literalDepth;
        }
        TypePtr type = inferExpression(node, expected);
        if (literal)
        {
            --literalDepth;
            settleLiteral(node, expected);
            settleLiteral(node, type);
        }
        if (type)
        {
            inferredTypes[nodeKey(node)] = type;
        }
        if (facts != nullptr && type)
        {
            facts->types[nodeKey(node)] = refined(type);
        }
        if (type && type->kind == TypeKind::Never)
        {
            diverging.insert(node.offset());
        }
        return type;
    }

    TypePtr inferExpression(const SyntaxNodeView& node, const TypePtr& expected)
    {
        switch (node.kind())
        {
        case Literal:
            return literalType(node, expected);
        case NameExpr:
            return inferName(node, expected);
        case FieldExpr:
        {
            const Denoted denoted = denote(node);
            return denoted.kind == Denotes::Value ? denoted.type : unknownType();
        }
        case CallExpr:
            return inferCall(node, expected);
        case BinaryExpr:
            return inferBinary(node, expected);
        case ComparisonExpr:
            inferComparison(node);
            return builtinType("бул");
        case LogicalExpr:
        case NotExpr:
            for (const SyntaxNodeView& child : node.nodes())
            {
                expectCondition(child);
            }
            return builtinType("бул");
        case MembershipExpr:
            checkMembership(node);
            return builtinType("бул");
        case IsExpr:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            if (!parts.empty())
            {
                const TypePtr scrutinee = infer(parts.front(), unknownType());
                if (parts.size() > 1 && !node.hasToken(KwNot))
                {
                    bindPattern(parts[1], scrutinee, mutablePlace(parts.front()));
                }
            }
            return builtinType("бул");
        }
        case CastExpr:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            if (parts.size() >= 2)
            {
                const TypePtr source = infer(parts.front(), unknownType());
                const TypePtr target = resolveType(parts.back(), typeContext);
                checkCast(source, target, node);
                settleLiteral(parts.front(), target);
                return target;
            }
            return unknownType();
        }
        case PrefixExpr:
            return inferPrefix(node, expected);
        case RefExpr:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            if (parts.empty())
            {
                return unknownType();
            }
            const TypePtr inner = infer(
                parts.back(), expected && expected->kind == TypeKind::Reference ? expected->inner : unknownType());
            const bool mutableAccess = node.hasToken(KwMut);
            if (mutableAccess)
            {
                expectMutable(
                    parts.back(), say("`&изм` берут только от изменяемого места", "`&изм` needs a mutable place"));
            }
            if (parts.back().kind() == IndexExpr && inner && inner->kind == TypeKind::Slice
                && parts.back().node(RangeExpr))
            {
                auto slice = std::make_shared<Type>(*inner);
                slice->mutableAccess = mutableAccess;
                return slice;
            }
            return referenceTo(inner, mutableAccess);
        }
        case IndexExpr:
            return inferIndex(node);
        case ParenExpr:
        {
            const std::vector<SyntaxNodeView> parts = node.nodes();
            return parts.empty() ? unknownType() : infer(parts.front(), expected);
        }
        case TupleExpr:
            return inferTuple(node, expected);
        case CompoundLiteral:
            return inferLiteral(node);
        case MatchExpr:
            return inferMatch(node, expected);
        case FunctionExpr:
            return inferClosure(node, expected);
        case RangeExpr:
            return inferRange(node);
        case AsmExpr:
            expectUnsafe(node, say("ассемблерная вставка", "inline assembly"));
            for (const SyntaxNodeView& child : node.nodes())
            {
                infer(child, unknownType());
            }
            return unknownType();
        case TogetherExpr:
            return inferTogether(node);
        default:
            for (const SyntaxNodeView& child : node.nodes())
            {
                if (child.kind() == Block)
                {
                    checkBlock(child);
                }
                else
                {
                    infer(child, unknownType());
                }
            }
            return unknownType();
        }
    }

    TypePtr inferTuple(const SyntaxNodeView& node, const TypePtr& expected)
    {
        TypePtr wanted = stripReferences(expected);
        if (wanted && wanted->kind == TypeKind::Optional)
        {
            wanted = stripReferences(wanted->inner);
        }
        const std::vector<SyntaxNodeView> elements = node.nodes();
        const bool shaped = wanted && wanted->kind == TypeKind::Tuple && wanted->arguments.size() == elements.size();
        auto tuple = std::make_shared<Type>();
        tuple->kind = TypeKind::Tuple;
        for (size_t index = 0; index < elements.size(); ++index)
        {
            const TypePtr hint = shaped ? wanted->arguments[index] : unknownType();
            const TypePtr actual = infer(elements[index], hint);
            const bool adopted = shaped && literalKind(actual) && compatible(actual, hint);
            tuple->arguments.push_back(adopted ? hint : settled(actual));
        }
        return tuple;
    }

    TypePtr inferTogether(const SyntaxNodeView& node)
    {
        const SyntaxNodeView list = node.node(ArgList);
        const std::vector<SyntaxNodeView> branches = list ? list.nodes() : std::vector<SyntaxNodeView>();
        const bool racing = node.token(Identifier).has_value();
        std::vector<TypePtr> types;
        for (const SyntaxNodeView& branch : branches)
        {
            TypePtr type = infer(branch, unknownType());
            if (racing)
            {
                const TypePtr function = valueOf(type);
                type = function && function->kind == TypeKind::Function ? function->inner : unknownType();
                if (function && concrete(function) && function->kind != TypeKind::Function)
                {
                    reportNode(303, branch,
                        say("ветвь `вместе.первый` — замыкание, а получен `",
                            "a `вместе.первый` branch is a closure, found `")
                            + show(function) + "`");
                }
            }
            types.push_back(valueOf(type));
        }
        if (types.empty() || std::any_of(types.begin(), types.end(), [](const TypePtr& type) { return !type; }))
        {
            return unknownType();
        }
        return racing ? racedType(types, branches) : joinedType(types, branches);
    }

    TypePtr resultOf(const TypePtr& success, const TypePtr& failure) const
    {
        const Entry* entry = declarations.lookup(declarations.prelude, std::string(RESULT_TYPE));
        return entry != nullptr && entry->kind == EntryKind::Type ? namedType(entry->type, {success, failure})
                                                                  : unknownType();
    }

    TypePtr racedType(const std::vector<TypePtr>& types, const std::vector<SyntaxNodeView>& branches)
    {
        if (!std::all_of(types.begin(), types.end(),
                [&](const TypePtr& type) { return isResultType(type) && type->arguments.size() == 2; }))
        {
            return unknownType();
        }
        TypePtr success = builtinType("никогда");
        TypePtr failure = builtinType("никогда");
        for (const TypePtr& type : types)
        {
            success = success->kind == TypeKind::Never ? type->arguments[0] : success;
            failure = failure->kind == TypeKind::Never ? type->arguments[1] : failure;
        }
        for (size_t index = 0; index < types.size(); ++index)
        {
            requireCompatible(types[index], resultOf(success, failure), branches[index]);
        }
        return resultOf(success, failure);
    }

    TypePtr joinedType(const std::vector<TypePtr>& types, const std::vector<SyntaxNodeView>& branches)
    {
        const bool fallible = std::all_of(types.begin(), types.end(),
            [&](const TypePtr& type) { return isResultType(type) && type->arguments.size() == 2; });
        std::vector<TypePtr> values;
        TypePtr failure = builtinType("никогда");
        for (const TypePtr& type : types)
        {
            const TypePtr value = fallible ? type->arguments[0] : type;
            if (value->kind != TypeKind::Void)
            {
                values.push_back(value);
            }
            if (fallible && failure->kind == TypeKind::Never)
            {
                failure = type->arguments[1];
            }
        }
        for (size_t index = 0; fallible && index < types.size(); ++index)
        {
            requireCompatible(types[index]->arguments[1], failure, branches[index]);
        }
        TypePtr joined = builtinType("пусто");
        if (values.size() == 1)
        {
            joined = values.front();
        }
        else if (values.size() > 1)
        {
            auto tuple = std::make_shared<Type>();
            tuple->kind = TypeKind::Tuple;
            tuple->arguments = values;
            joined = tuple;
        }
        return fallible ? resultOf(joined, failure) : joined;
    }

    TypePtr inferRange(const SyntaxNodeView& node)
    {
        TypePtr element = unknownType();
        for (const SyntaxNodeView& child : node.nodes())
        {
            const TypePtr type = infer(child, isNumeric(element) ? element : unknownType());
            const TypePtr value = valueOf(type);
            expectInteger(value, child);
            if (isNumeric(element) && isNumeric(value) && element->builtin != value->builtin)
            {
                reportConversion(element, value, child);
            }
            else if (element->kind == TypeKind::Unknown || element->kind == TypeKind::LiteralInteger)
            {
                element = value ? value : unknownType();
            }
        }
        const Entry* range = declarations.lookup(&module, "Диапазон");
        if (range == nullptr || range->kind != EntryKind::Type)
        {
            return unknownType();
        }
        for (const SyntaxNodeView& child : node.nodes())
        {
            settleLiteral(child, element);
        }
        const bool full = node.nodes().empty();
        return namedType(range->type, {full ? builtinType("разм") : settled(element)});
    }

    void checkCast(const TypePtr& source, const TypePtr& target, const SyntaxNodeView& node)
    {
        const TypePtr from = valueOf(source);
        const TypePtr to = refined(target);
        if (!concrete(from) || !concrete(to) || sameType(from, to))
        {
            return;
        }
        const bool scalarSource = integerKind(from) || from->kind == TypeKind::Float
            || from->kind == TypeKind::LiteralFloat || from->kind == TypeKind::Char || from->kind == TypeKind::Bool;
        const bool address = source && (source->kind == TypeKind::Reference || source->kind == TypeKind::Pointer);
        if ((isNumeric(to) && scalarSource)
            || (to->kind == TypeKind::Char && (integerKind(from) || from->kind == TypeKind::Char))
            || (to->kind == TypeKind::Pointer && (address || integerKind(from)))
            || (from->kind == TypeKind::Pointer && integerKind(to)))
        {
            return;
        }
        reportNode(326, node,
            say("`как` из `", "`как` from `") + show(from) + say("` в `", "` to `") + show(to)
                + say("` не определено: приводят числа, `сим` и `бул` в числа, целые в `сим`",
                    "` is not defined: numbers, `сим` and `бул` convert to numbers, integers to `сим`"));
    }

    TypePtr literalType(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const std::vector<SyntaxToken> tokens = node.tokens();
        if (tokens.empty())
        {
            return unknownType();
        }
        const SyntaxToken& token = tokens.front();
        switch (token.kind)
        {
        case Integer:
            if (expected && expected->kind == TypeKind::Integer)
            {
                return expected;
            }
            if (expected && expected->kind == TypeKind::Float)
            {
                return expected;
            }
            return builtinType("компил_цел");
        case Float:
            return expected && expected->kind == TypeKind::Float ? expected : builtinType("компил_вещ");
        case String:
        case RawString:
            return expected && expected->kind == TypeKind::Slice && expected->builtin == SENTINEL ? expected
                                                                                                  : builtinType("стр");
        case Char:
            return builtinType("сим");
        case Byte:
            return builtinType("н8");
        case KwTrue:
        case KwFalse:
            return builtinType("бул");
        default:
            return unknownType();
        }
    }

    void checkLiteralRange(const SyntaxToken& token, const TypePtr& type, bool negative)
    {
        const std::optional<IntegerRange> range = integerRange(type->builtin);
        if (!range || range->wide)
        {
            return;
        }
        std::string digits;
        for (const char symbol : token.text)
        {
            if (symbol != '_')
            {
                digits += symbol;
            }
        }
        int base = 10;
        if (digits.starts_with("0x"))
        {
            base = 16;
            digits = digits.substr(2);
        }
        else if (digits.starts_with("0b"))
        {
            base = 2;
            digits = digits.substr(2);
        }
        uint64_t value = 0;
        bool overflow = false;
        for (const char symbol : digits)
        {
            const int digit = symbol >= '0' && symbol <= '9' ? symbol - '0'
                : symbol >= 'a' && symbol <= 'f'             ? symbol - 'a' + 10
                : symbol >= 'A' && symbol <= 'F'             ? symbol - 'A' + 10
                                                             : 0;
            const uint64_t limit = (UINT64_MAX - static_cast<uint64_t>(digit)) / static_cast<uint64_t>(base);
            if (value > limit)
            {
                overflow = true;
                break;
            }
            value = value * static_cast<uint64_t>(base) + static_cast<uint64_t>(digit);
        }
        const bool fits = !overflow && (negative ? value <= range->negativeLimit : value <= range->maximum);
        if (fits)
        {
            return;
        }
        const std::string written = (negative ? "-" : "") + std::string(token.text);
        report(305, token.offset, static_cast<uint32_t>(token.text.size()),
            say("литерал `", "literal `") + written + say("` не помещается в `", "` does not fit `") + type->builtin
                + say("`: допустимо от ", "`: the range is ") + range->minimumText + say(" до ", " to ")
                + range->maximumText);
    }

    TypePtr inferName(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const std::optional<SyntaxToken> name = node.token(Identifier);
        if (name && local(nameKey(name->text)) == nullptr && startsUppercase(name->text))
        {
            const std::string key = nameKey(name->text);
            const TypePtr stripped = expected;
            if (stripped && stripped->kind == TypeKind::Optional && key == "Ничего")
            {
                noteName(node, NameFact{NameKind::Variant, 0, nullptr, nullptr, {}, expected, key});
                return expected;
            }
            if (stripped && stripped->kind == TypeKind::Named && stripped->decl->kind == DeclKind::Enum)
            {
                for (const VariantDecl& variant : stripped->decl->variants)
                {
                    if (variant.key == key)
                    {
                        noteName(node, NameFact{NameKind::Variant, 0, nullptr, nullptr, {}, expected, key});
                        return expected;
                    }
                }
            }
        }
        const Denoted denoted = denote(node);
        if (denoted.kind == Denotes::Function && denoted.function != nullptr)
        {
            return functionValueType(*denoted.function);
        }
        return denoted.kind == Denotes::Value ? denoted.type : unknownType();
    }

    TypePtr functionValueType(const FunctionInfo& function)
    {
        if (!function.ownerParameters.empty() || function.owner != nullptr || !function.builtinOwner.empty())
        {
            return unknownType();
        }
        auto type = std::make_shared<Type>();
        type->kind = TypeKind::Function;
        const TypeContext context{function.module, {}, nullptr, {}};
        if (const SyntaxNodeView list = function.signature.node(ParamList))
        {
            for (const SyntaxNodeView& parameter : list.nodes())
            {
                const std::vector<SyntaxNodeView> parts = parameter.nodes();
                if (parameter.kind() != Param || parameter.hasToken(KwComptime) || parameter.hasToken(KwSelf)
                    || parameter.hasToken(Ellipsis) || parts.empty())
                {
                    return unknownType();
                }
                type->arguments.push_back(resolveType(parts.front(), context));
            }
        }
        bool afterArrow = false;
        function.signature.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterArrow = afterArrow || token->kind == Arrow;
                return;
            }
            if (afterArrow && child.kind() != ParamList && !type->inner)
            {
                type->inner = resolveType(child, context);
            }
        });
        if (!type->inner)
        {
            type->inner = builtinType("пусто");
        }
        return type;
    }

    TypePtr inferCall(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        const SyntaxNodeView arguments = node.node(ArgList);
        std::vector<SyntaxNodeView> values = arguments ? arguments.nodes() : std::vector<SyntaxNodeView>();
        if (parts.empty())
        {
            return unknownType();
        }
        const SyntaxNodeView callee = parts.front();
        if (callee.kind() == NameExpr && callee.token(Identifier)
            && local(nameKey(callee.token(Identifier)->text)) == nullptr
            && startsUppercase(callee.token(Identifier)->text))
        {
            const std::string key = nameKey(callee.token(Identifier)->text);
            const TypePtr variant = inferVariant(key, values, expected, node);
            if (variant)
            {
                return variant;
            }
        }
        Denoted target;
        TypePtr receiver;
        if (callee.kind() == FieldExpr)
        {
            const std::vector<SyntaxNodeView> calleeParts = callee.nodes();
            const std::optional<SyntaxToken> member = callee.token(Identifier);
            if (!calleeParts.empty() && member)
            {
                const Denoted owner = denote(calleeParts.front());
                if (owner.kind == Denotes::Value)
                {
                    const TypePtr stripped = refined(stripReferences(owner.type));
                    if (const std::optional<TypePtr> builtin = sliceMethod(stripped, *member, values, node))
                    {
                        return *builtin;
                    }
                    if (const std::optional<TypePtr> builtin = pointerMethod(stripped, *member, values, node))
                    {
                        return *builtin;
                    }
                    const FunctionInfo* method = nullptr;
                    if (stripped && stripped->kind == TypeKind::Named)
                    {
                        method = declarations.method(stripped->decl, "", nameKey(member->text));
                    }
                    else if (stripped && !stripped->builtin.empty())
                    {
                        method = declarations.method(nullptr, stripped->builtin, nameKey(member->text));
                    }
                    if (method != nullptr)
                    {
                        return callFunction(*method, node, values, stripped, true, expected);
                    }
                    if (const std::optional<TraitMethod> viaTrait = traitMethod(stripped, nameKey(member->text)))
                    {
                        return callFunction(
                            *viaTrait->function, node, values, stripped, true, expected, viaTrait->substitution);
                    }
                    for (TypePtr inner = unwrapUnique(stripped); inner; inner = unwrapUnique(inner))
                    {
                        const std::string key = nameKey(member->text);
                        if (const FunctionInfo* found = inherentMethod(inner, key))
                        {
                            return callFunction(*found, node, values, inner, true, expected);
                        }
                        if (const std::optional<TraitMethod> viaTrait = traitMethod(inner, key))
                        {
                            return callFunction(
                                *viaTrait->function, node, values, inner, true, expected, viaTrait->substitution);
                        }
                    }
                    reportMissingMember(stripped, *member, say("метода", "method"));
                    if (stripped && stripped->kind == TypeKind::Named && stripped->decl->kind == DeclKind::Struct)
                    {
                        if (const TypePtr field = structField(stripped, nameKey(member->text)))
                        {
                            return callValue(field, node, values);
                        }
                    }
                    if (!rigidParameter(stripped))
                    {
                        reportMissingMethod(stripped, *member);
                    }
                    inferArguments(values);
                    return unknownType();
                }
                target = denote(callee);
                if (target.kind == Denotes::Value && target.type && target.type->kind == TypeKind::Named
                    && target.type->decl->kind == DeclKind::Enum)
                {
                    checkPayload(target.type, nameKey(member->text), values, node);
                    noteVariant(node, target.type, nameKey(member->text));
                    return target.type;
                }
            }
        }
        else
        {
            target = denote(callee);
        }
        if (target.kind == Denotes::Function && target.function != nullptr)
        {
            receiver = target.type;
            return callFunction(*target.function, node, values, receiver, false, expected);
        }
        if (target.kind == Denotes::Type)
        {
            inferArguments(values);
            return unknownType();
        }
        if (target.kind == Denotes::Value)
        {
            return callValue(target.type, node, values);
        }
        inferArguments(values);
        return unknownType();
    }

    TypePtr unwrapUnique(const TypePtr& type) const
    {
        if (!type || type->kind != TypeKind::Named || type->decl->key != "Уник"
            || type->decl->module != declarations.prelude || type->arguments.size() != 1)
        {
            return nullptr;
        }
        const TypePtr inner = stripReferences(type->arguments.front());
        return opaque(inner) ? nullptr : inner;
    }

    std::optional<TypePtr> sliceMethod(const TypePtr& receiver, const SyntaxToken& member,
        const std::vector<SyntaxNodeView>& values, const SyntaxNodeView& node)
    {
        if (!receiver || (receiver->kind != TypeKind::Slice && receiver->kind != TypeKind::Array))
        {
            return std::nullopt;
        }
        const std::string key = nameKey(member.text);
        if (key == "перечислить" || key == "указатель" || key == "разделить")
        {
            CallFact fact;
            fact.kind = CalleeKind::Intrinsic;
            fact.receiver = receiver;
            fact.name = key;
            noteCall(node, std::move(fact));
        }
        if (key == "перечислить")
        {
            if (!values.empty())
            {
                reportArity(node, "перечислить", 0, values.size(), false);
            }
            inferArguments(values);
            const Entry* entry = declarations.lookup(declarations.prelude, "ПеречислениеМассива");
            return entry != nullptr && entry->kind == EntryKind::Type ? namedType(entry->type, {receiver->inner})
                                                                      : unknownType();
        }
        if (key == "указатель")
        {
            if (!values.empty())
            {
                reportArity(node, "указатель", 0, values.size(), false);
            }
            inferArguments(values);
            auto pointer = std::make_shared<Type>();
            pointer->kind = TypeKind::Pointer;
            pointer->inner = receiver->inner;
            return pointer;
        }
        if (key == "разделить")
        {
            if (values.size() != 1)
            {
                reportArity(node, "разделить", 1, values.size(), false);
            }
            const TypePtr size = builtinType("разм");
            for (const SyntaxNodeView& value : values)
            {
                expectCompatible(infer(value, size), size, value, SyntaxNodeView());
            }
            auto slice = std::make_shared<Type>();
            slice->kind = TypeKind::Slice;
            slice->mutableAccess = node.child(0).kind() == FieldExpr && mutablePlace(node.child(0).child(0));
            slice->inner = receiver->inner;
            auto pair = std::make_shared<Type>();
            pair->kind = TypeKind::Tuple;
            pair->arguments = {slice, slice};
            return pair;
        }
        return std::nullopt;
    }

    std::optional<TypePtr> pointerMethod(const TypePtr& receiver, const SyntaxToken& member,
        const std::vector<SyntaxNodeView>& values, const SyntaxNodeView& node)
    {
        if (!receiver || receiver->kind != TypeKind::Pointer || nameKey(member.text) != "доНуля")
        {
            return std::nullopt;
        }
        if (!values.empty())
        {
            reportArity(node, "доНуля", 0, values.size(), false);
        }
        inferArguments(values);
        expectUnsafe(
            node, say("чтение до нуля через сырой указатель (`доНуля`)", "`доНуля` reads through a raw pointer"));
        CallFact fact;
        fact.kind = CalleeKind::Intrinsic;
        fact.receiver = receiver;
        fact.name = "доНуля";
        noteCall(node, std::move(fact));
        requireCompatible(receiver->inner, builtinType("н8"), node);
        auto text = std::make_shared<Type>();
        text->kind = TypeKind::Slice;
        text->builtin = SENTINEL;
        text->inner = builtinType("н8");
        return text;
    }

    TypePtr structField(const TypePtr& owner, const std::string& key)
    {
        for (const FieldDecl& field : owner->decl->fields)
        {
            if (field.key == key)
            {
                return resolveType(field.type, contextFor(owner));
            }
        }
        return nullptr;
    }

    TypePtr callValue(const TypePtr& callee, const SyntaxNodeView& node, const std::vector<SyntaxNodeView>& values)
    {
        const TypePtr function = stripReferences(callee);
        if (!function || function->kind != TypeKind::Function)
        {
            if (concrete(function))
            {
                reportNode(320, node,
                    say("значение типа `", "a value of type `") + show(function)
                        + say("` не вызывают: это не функция", "` cannot be called: it is not a function"));
            }
            inferArguments(values);
            return unknownType();
        }
        if (!arityFits(values.size(), function->arguments.size(), function->variadic))
        {
            reportArity(node, text(node.child(0)), function->arguments.size(), values.size(), function->variadic);
        }
        CallFact fact;
        fact.kind = CalleeKind::Value;
        fact.receiver = function;
        fact.result = function->inner;
        noteCall(node, std::move(fact));
        for (size_t index = 0; index < values.size(); ++index)
        {
            const TypePtr declared = index < function->arguments.size() ? function->arguments[index] : unknownType();
            const TypePtr actual = infer(values[index], declared);
            expectCompatible(actual, declared, values[index], SyntaxNodeView());
        }
        return function->inner ? function->inner : unknownType();
    }

    static bool arityFits(size_t given, size_t wanted, bool variadic)
    {
        return variadic ? given >= wanted : given == wanted;
    }

    void checkPayload(const TypePtr& owner, const std::string& variant, const std::vector<SyntaxNodeView>& values,
        const SyntaxNodeView& node)
    {
        const auto declared = std::find_if(owner->decl->variants.begin(), owner->decl->variants.end(),
            [&](const VariantDecl& candidate) { return candidate.key == variant; });
        if (declared == owner->decl->variants.end())
        {
            inferArguments(values);
            return;
        }
        const std::vector<TypePtr> payload = variantPayload(owner, variant);
        const bool empty = values.empty() && payload.size() == 1 && payload.front()->kind == TypeKind::Void;
        if (payload.size() != values.size() && !empty)
        {
            reportNode(324, node,
                say("у варианта `", "variant `") + declared->display + say("` полей нагрузки: ", "` has ")
                    + std::to_string(payload.size()) + say(", а значений: ", " payload field(s), but ")
                    + std::to_string(values.size()) + say("", " value(s) were given"));
        }
        for (size_t index = 0; index < values.size(); ++index)
        {
            const TypePtr wanted = index < payload.size() ? payload[index] : unknownType();
            expectCompatible(infer(values[index], wanted), wanted, values[index], SyntaxNodeView());
        }
    }

    void inferArguments(const std::vector<SyntaxNodeView>& values)
    {
        for (const SyntaxNodeView& value : values)
        {
            infer(value, unknownType());
        }
    }

    TypePtr inferVariant(const std::string& key, const std::vector<SyntaxNodeView>& values, const TypePtr& expected,
        const SyntaxNodeView& node)
    {
        if (key == "Есть")
        {
            const TypePtr inner = expected && expected->kind == TypeKind::Optional ? expected->inner : unknownType();
            const TypePtr value = values.empty() ? unknownType() : infer(values.front(), inner);
            if (!values.empty())
            {
                expectCompatible(value, inner, values.front(), SyntaxNodeView());
            }
            if (values.size() != 1)
            {
                reportNode(324, node,
                    say("у варианта `Есть` полей нагрузки: 1, а значений: ", "variant `Есть` has 1 payload field, but ")
                        + std::to_string(values.size()) + say("", " value(s) were given"));
            }
            const TypePtr wrapped =
                expected && expected->kind == TypeKind::Optional ? expected : optionalOf(settled(value));
            noteVariant(node, wrapped, key);
            return wrapped;
        }
        if (expected && expected->kind == TypeKind::Named && expected->decl->kind == DeclKind::Enum)
        {
            for (const VariantDecl& variant : expected->decl->variants)
            {
                if (variant.key != key)
                {
                    continue;
                }
                checkPayload(expected, key, values, node);
                noteVariant(node, expected, key);
                return expected;
            }
        }
        if (key == "Успех" || key == "Ошибка")
        {
            inferArguments(values);
            return unknownType();
        }
        return nullptr;
    }

    static bool mentions(const TypePtr& type, const std::set<uint64_t>& placeholders)
    {
        if (!type)
        {
            return false;
        }
        if (type->placeholder != 0 && placeholders.contains(type->placeholder))
        {
            return true;
        }
        if (type->inner && mentions(type->inner, placeholders))
        {
            return true;
        }
        return std::any_of(type->arguments.begin(), type->arguments.end(),
            [&](const TypePtr& argument) { return mentions(argument, placeholders); });
    }

    void unify(const TypePtr& pattern, const TypePtr& actual, const std::map<uint64_t, std::string>& keys,
        std::map<std::string, TypePtr>& substitution, std::map<std::string, SyntaxNodeView>& sources,
        const SyntaxNodeView& source)
    {
        if (!pattern || !actual)
        {
            return;
        }
        if (const auto key = keys.find(pattern->placeholder); pattern->placeholder != 0 && key != keys.end())
        {
            if (substitution[key->second]->placeholder == pattern->placeholder && !containsOpaque(actual)
                && actual->kind != TypeKind::Never && actual->kind != TypeKind::LiteralInteger
                && actual->kind != TypeKind::LiteralFloat)
            {
                substitution[key->second] = settled(actual);
                sources[key->second] = source;
            }
            return;
        }
        const TypePtr target = actual->kind == TypeKind::Reference && pattern->kind != TypeKind::Reference
            ? stripReferences(actual)
            : actual;
        if (pattern->kind != target->kind || pattern->decl != target->decl)
        {
            return;
        }
        if (pattern->inner && target->inner)
        {
            unify(pattern->inner, target->inner, keys, substitution, sources, source);
        }
        for (size_t index = 0; index < pattern->arguments.size() && index < target->arguments.size(); ++index)
        {
            unify(pattern->arguments[index], target->arguments[index], keys, substitution, sources, source);
        }
    }

    struct UnifiedArgument
    {
        SyntaxNodeView value;
        SyntaxNodeView declared;
        TypePtr actual;
    };

    static bool hasSelfParameter(const FunctionInfo& function)
    {
        const SyntaxNodeView list = function.signature.node(ParamList);
        if (!list)
        {
            return false;
        }
        const std::vector<SyntaxNodeView> parameters = list.nodes();
        return std::any_of(parameters.begin(), parameters.end(),
            [](const SyntaxNodeView& parameter) { return parameter.kind() == Param && parameter.hasToken(KwSelf); });
    }

    bool denotesType(const SyntaxNodeView& node)
    {
        if (node.kind() == NameExpr)
        {
            const std::optional<SyntaxToken> name = node.token(Identifier);
            if (name && local(nameKey(name->text)) != nullptr)
            {
                return false;
            }
            if (name && builtinType(normalizedName(name->text))->kind != TypeKind::Unknown)
            {
                return true;
            }
        }
        if (node.kind() == NameExpr || node.kind() == FieldExpr || node.kind() == CallExpr)
        {
            return denote(node).kind == Denotes::Type;
        }
        return node.kind() != Literal && node.kind() != RefExpr && node.kind() != BinaryExpr
            && resolveType(node, typeContext)->kind != TypeKind::Unknown;
    }

    static bool mentionsName(const SyntaxNodeView& node, const std::string& key)
    {
        bool found = false;
        node.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (found)
            {
                return;
            }
            if (token)
            {
                found = token->kind == Identifier && nameKey(token->text) == key;
                return;
            }
            found = mentionsName(child, key);
        });
        return found;
    }

    void reportUninferable(const FunctionInfo& function, const SyntaxNodeView& call,
        const std::vector<SyntaxNodeView>& parameters,
        const std::vector<std::pair<std::string, SyntaxNodeView>>& comptimeParameters)
    {
        for (const auto& [key, parameter] : comptimeParameters)
        {
            const std::vector<SyntaxNodeView> parts = parameter.nodes();
            const TypePtr bound = parts.empty()
                ? unknownType()
                : resolveType(parts.front(), TypeContext{function.module, {}, nullptr, {}});
            const std::optional<SyntaxToken> boundName = parts.empty() ? std::nullopt : parts.front().token(Identifier);
            const bool typeParameter = (boundName && nameKey(boundName->text) == "тип")
                || (bound->kind == TypeKind::Named && bound->decl->kind == DeclKind::Trait);
            if (!typeParameter)
            {
                continue;
            }
            const bool inferable = std::any_of(parameters.begin(), parameters.end(), [&](const SyntaxNodeView& other)
            { return !other.hasToken(KwComptime) && !other.nodes().empty() && mentionsName(other, key); });
            if (inferable)
            {
                continue;
            }
            const std::optional<SyntaxToken> name = parameter.token(Identifier);
            const std::string display = name ? normalizedName(name->text) : std::string();
            reportNode(317, call,
                say("`компил`-параметр `", "`компил` parameter `") + display + say("` функции `", "` of function `")
                    + function.display
                    + say("` не выводится из аргументов: напишите его первым аргументом вызова",
                        "` cannot be inferred from the arguments: pass it as the first argument of the call"),
                {ReportNote{parameter.offset(), static_cast<uint32_t>(text(parameter).size()),
                    say("параметр встречается только в результате", "the parameter appears only in the result")}});
        }
    }

    bool pointerSignature(const FunctionInfo& function)
    {
        const TypeContext context{function.module, {}, nullptr, {}};
        bool pointers = false;
        const auto note = [&](const SyntaxNodeView& type)
        {
            TypePtr resolved = resolveType(type, context);
            while (resolved && resolved->kind == TypeKind::Optional)
            {
                resolved = resolved->inner;
            }
            pointers = pointers || (resolved && resolved->kind == TypeKind::Pointer);
        };
        if (const SyntaxNodeView list = function.signature.node(ParamList))
        {
            for (const SyntaxNodeView& parameter : list.nodes())
            {
                if (parameter.kind() == Param && !parameter.nodes().empty())
                {
                    note(parameter.nodes().front());
                }
            }
        }
        bool afterArrow = false;
        function.signature.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterArrow = afterArrow || token->kind == Arrow;
                return;
            }
            if (afterArrow && child.kind() != ParamList)
            {
                note(child);
                afterArrow = false;
            }
        });
        return pointers;
    }

    static bool foreignFunction(const FunctionInfo& function)
    {
        return function.module->kind == ModuleKind::CHeader || function.signature.hasToken(KwExtern);
    }

    bool weakensToC(const TypePtr& actual, const TypePtr& declared) const
    {
        if (!actual || !declared)
        {
            return false;
        }
        const bool nullable = declared->kind == TypeKind::Optional;
        const TypePtr pointer = nullable ? declared->inner : declared;
        if (!pointer || pointer->kind != TypeKind::Pointer)
        {
            return false;
        }
        TypePtr given = nullable && actual->kind == TypeKind::Optional ? actual->inner : actual;
        if (!given || (given->kind != TypeKind::Reference && given->kind != TypeKind::Pointer))
        {
            return false;
        }
        return pointer->inner->kind == TypeKind::Void || compatible(stripReferences(given->inner), pointer->inner);
    }

    TypePtr declaredResult(const FunctionInfo& function, const TypeContext& context)
    {
        bool afterArrow = false;
        TypePtr result;
        function.signature.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterArrow = afterArrow || token->kind == Arrow;
                return;
            }
            if (afterArrow && child.kind() != ParamList)
            {
                result = resolveType(child, context);
                afterArrow = false;
            }
        });
        return result;
    }

    TypePtr callFunction(const FunctionInfo& function, const SyntaxNodeView& call,
        const std::vector<SyntaxNodeView>& values, const TypePtr& receiver, bool instance, const TypePtr& expected,
        const std::map<std::string, TypePtr>& extra = {})
    {
        TypeContext context{function.module, extra, receiver, {}};
        std::map<uint64_t, std::string> placeholderKeys;
        std::set<uint64_t> placeholders;
        std::map<std::string, SyntaxNodeView> sources;
        for (size_t index = 0; index < function.ownerParameters.size(); ++index)
        {
            const std::string& key = function.ownerParameters[index];
            const bool known = receiver && receiver->kind == TypeKind::Named && index < receiver->arguments.size()
                && isKnown(receiver->arguments[index]);
            if (known)
            {
                context.substitution[key] = receiver->arguments[index];
                continue;
            }
            if (instance)
            {
                context.substitution[key] = unknownType();
                continue;
            }
            const TypePtr placeholder = placeholderType(key);
            context.substitution[key] = placeholder;
            placeholderKeys[placeholder->placeholder] = key;
            placeholders.insert(placeholder->placeholder);
        }
        if (!placeholders.empty() && isKnown(expected))
        {
            const TypePtr declared = declaredResult(function, context);
            if (declared && mentions(declared, placeholders))
            {
                unify(declared, stripReferences(expected), placeholderKeys, context.substitution, sources, call);
            }
        }
        std::vector<SyntaxNodeView> parameters;
        if (const SyntaxNodeView list = function.signature.node(ParamList))
        {
            for (const SyntaxNodeView& parameter : list.nodes())
            {
                if (parameter.kind() == Param && !parameter.hasToken(KwSelf))
                {
                    parameters.push_back(parameter);
                }
            }
        }
        size_t comptime = 0;
        bool variadic = false;
        for (const SyntaxNodeView& parameter : parameters)
        {
            comptime += parameter.hasToken(KwComptime) ? 1 : 0;
            variadic = variadic || parameter.hasToken(Ellipsis);
        }
        const bool explicitTypes = comptime > 0
            && (variadic ? values.size() + 1 >= parameters.size() && !values.empty() && denotesType(values.front())
                         : values.size() == parameters.size());
        std::vector<UnifiedArgument> unified;
        std::vector<std::pair<std::string, SyntaxNodeView>> comptimeParameters;
        size_t valueIndex = 0;
        for (const SyntaxNodeView& parameter : parameters)
        {
            const std::optional<SyntaxToken> name = parameter.token(Identifier);
            if (parameter.hasToken(KwComptime))
            {
                if (!name)
                {
                    continue;
                }
                const std::string key = nameKey(name->text);
                comptimeParameters.emplace_back(key, parameter);
                if (explicitTypes && valueIndex < values.size())
                {
                    context.substitution[key] = resolveType(values[valueIndex], typeContext);
                    sources[key] = values[valueIndex];
                    noteName(values[valueIndex],
                        NameFact{NameKind::Type, 0, nullptr, nullptr, {}, context.substitution[key], {}});
                    ++valueIndex;
                }
                else
                {
                    const TypePtr placeholder = placeholderType(normalizedName(name->text));
                    context.substitution[key] = placeholder;
                    placeholderKeys[placeholder->placeholder] = key;
                    placeholders.insert(placeholder->placeholder);
                }
                continue;
            }
            if (valueIndex >= values.size())
            {
                break;
            }
            if (parameter.hasToken(Ellipsis))
            {
                for (; valueIndex < values.size(); ++valueIndex)
                {
                    infer(values[valueIndex], unknownType());
                }
                break;
            }
            const std::vector<SyntaxNodeView> parts = parameter.nodes();
            const TypePtr declared = parts.empty() ? unknownType() : resolveType(parts.front(), context);
            if (mentions(declared, placeholders))
            {
                const TypePtr actual = infer(values[valueIndex], unknownType());
                unify(declared, actual, placeholderKeys, context.substitution, sources, values[valueIndex]);
                unified.push_back(UnifiedArgument{values[valueIndex], parts.front(), actual});
            }
            else
            {
                const TypePtr actual = infer(values[valueIndex], declared);
                if (foreignFunction(function) && weakensToC(actual, declared))
                {
                    noteExpected(values[valueIndex], declared);
                }
                else
                {
                    expectCompatible(actual, declared, values[valueIndex], SyntaxNodeView());
                }
            }
            ++valueIndex;
        }
        for (; valueIndex < values.size(); ++valueIndex)
        {
            infer(values[valueIndex], unknownType());
        }
        for (const UnifiedArgument& argument : unified)
        {
            if (literalKind(argument.actual))
            {
                unify(resolveType(argument.declared, context), settled(argument.actual), placeholderKeys,
                    context.substitution, sources, argument.value);
            }
        }
        for (const auto& [placeholder, key] : placeholderKeys)
        {
            if (context.substitution[key]->placeholder == placeholder)
            {
                context.substitution[key] = unknownType();
            }
        }
        for (const UnifiedArgument& argument : unified)
        {
            expectCompatible(
                argument.actual, resolveType(argument.declared, context), argument.value, SyntaxNodeView());
        }
        if (!explicitTypes)
        {
            reportUninferable(function, call, parameters, comptimeParameters);
        }
        const size_t regular = parameters.size() - comptime - (variadic ? 1 : 0);
        const size_t wanted =
            regular + (explicitTypes ? comptime : 0) + (!instance && hasSelfParameter(function) ? 1 : 0);
        if (!arityFits(values.size(), wanted, variadic))
        {
            reportArity(call, function.display, wanted, values.size(), variadic);
        }
        if (checkFunctionBounds(function, comptimeParameters, context, sources))
        {
            maybeInstantiate(function, context, comptimeParameters, call);
        }
        if (foreignFunction(function) && pointerSignature(function))
        {
            expectUnsafe(call,
                say("вызов C-функции `", "calling the C function `") + function.display
                    + say("` с указателями", "` with pointers"));
        }
        if (instance && !hiddenReceiver && mutatesSelf(function.signature) && call.kind() == CallExpr
            && call.child(0).kind() == FieldExpr)
        {
            expectMutable(call.child(0).child(0),
                say("метод `", "method `") + function.display
                    + say("` изменяет получателя (`&изм сам`)", "` mutates the receiver (`&изм сам`)"));
        }
        if (function.requiresRegion && !regionContext && !functions.empty())
        {
            const FunctionScope& enclosing = functions.back();
            reportNode(316, call,
                say("вызову `", "the call to `") + function.display
                    + say("` нужен контекст `Регион`, а функция `", "` needs a `Регион` context, but function `")
                    + enclosing.name + say("` его не требует", "` does not require it"),
                {ReportNote{enclosing.nameOffset, enclosing.nameLength,
                    enclosing.open ? say("сигнатуру `откр`-функции меняет человек: это изменение API",
                                         "a person changes the signature of an `откр` function: it is an API change")
                                   : say("исправление дописывает `требует Регион` в эту сигнатуру",
                                         "the fix adds `требует Регион` to this signature")}});
        }
        const TypePtr declared = declaredResult(function, context);
        const TypePtr result = declared ? declared : builtinType("пусто");
        noteFunctionCall(function, call, context, comptimeParameters, receiver, result);
        return result;
    }

    void noteFunctionCall(const FunctionInfo& function, const SyntaxNodeView& call, const TypeContext& context,
        const std::vector<std::pair<std::string, SyntaxNodeView>>& comptimeParameters, const TypePtr& receiver,
        const TypePtr& result)
    {
        if (facts == nullptr)
        {
            return;
        }
        CallFact fact;
        fact.function = &function;
        fact.receiver = receiver;
        fact.result = result;
        if (function.signature.kind() == Signature && function.item.kind() == Signature)
        {
            const bool dynamic = receiver && receiver->kind == TypeKind::Named && receiver->builtin == DYN_MARK;
            fact.kind = dynamic ? CalleeKind::Dynamic : CalleeKind::Derived;
            fact.name = function.key;
        }
        std::vector<std::string> keys = function.ownerParameters;
        for (const auto& [key, parameter] : comptimeParameters)
        {
            if (typeParameter(parameter, function.module))
            {
                keys.push_back(key);
            }
        }
        for (const std::string& key : keys)
        {
            const auto found = context.substitution.find(key);
            if (found != context.substitution.end())
            {
                fact.bindings.emplace_back(key, refined(found->second));
            }
        }
        facts->calls[nodeKey(call)] = std::move(fact);
    }

    static std::string_view operatorMethod(SyntaxKind kind)
    {
        switch (kind)
        {
        case Plus:
            return "сложить";
        case Minus:
            return "вычесть";
        case Star:
            return "умножить";
        case Slash:
            return "разделить";
        case Percent:
            return "остаток";
        default:
            return {};
        }
    }

    bool rigidParameter(const TypePtr& type) const
    {
        if (!type || type->kind != TypeKind::Parameter || openComptime > 0)
        {
            return false;
        }
        const auto found = typeContext.bounds.find(type->builtin);
        return found != typeContext.bounds.end() && !found->second.empty();
    }

    std::string boundsText(const TypePtr& parameter) const
    {
        const auto found = typeContext.bounds.find(parameter->builtin);
        if (found == typeContext.bounds.end() || found->second.empty())
        {
            return {};
        }
        std::string joined;
        for (const TypePtr& bound : found->second)
        {
            joined += (joined.empty() ? "`" : "`, `") + bound->decl->display;
        }
        return joined + "`";
    }

    void reportMissingMember(const TypePtr& receiver, const SyntaxToken& member, const std::string& what)
    {
        const bool dyn = receiver && receiver->kind == TypeKind::Named && receiver->builtin == DYN_MARK;
        if (!rigidParameter(receiver) && !(dyn && openComptime == 0))
        {
            return;
        }
        const std::string bounds = dyn ? "`" + receiver->decl->display + "`" : boundsText(receiver);
        report(318, member.offset, static_cast<uint32_t>(member.text.size()),
            say("у `", "`") + show(receiver) + say("` нет ", "` has no ") + what + " `" + normalizedName(member.text)
                + say("`: его не объявляет типаж ", "`: it is not declared by trait ") + bounds);
    }

    void reportMissingOperator(
        const TypePtr& receiver, std::string_view sign, std::string_view trait, const SyntaxNodeView& node)
    {
        reportNode(318, node,
            say("у `", "`") + show(receiver) + say("` нет оператора `", "` has no operator `") + std::string(sign)
                + say("`: его даёт типаж `", "`: it comes from trait `") + std::string(trait)
                + say("`, а ограничение параметра — ", "`, while the parameter is bounded by ") + boundsText(receiver));
    }

    bool boundedByKey(const TypePtr& parameter, std::string_view key) const
    {
        const auto found = typeContext.bounds.find(parameter->builtin);
        return found != typeContext.bounds.end()
            && std::any_of(found->second.begin(), found->second.end(),
                [&](const TypePtr& bound) { return bound->decl->key == key; });
    }

    static std::string_view operatorTrait(SyntaxKind kind)
    {
        switch (kind)
        {
        case Plus:
            return "Сложение";
        case Minus:
            return "Вычитание";
        case Star:
            return "Умножение";
        case Slash:
            return "Деление";
        case Percent:
            return "Остаток";
        case EqEq:
        case NotEq:
            return "Равенство";
        case Less:
        case Greater:
        case LessEq:
        case GreaterEq:
            return "Сравнение";
        default:
            return {};
        }
    }

    static std::string_view operatorSign(SyntaxKind kind)
    {
        switch (kind)
        {
        case Plus:
            return "+";
        case Minus:
            return "-";
        case Star:
            return "*";
        case Slash:
            return "/";
        case Percent:
            return "%";
        case EqEq:
            return "==";
        case NotEq:
            return "!=";
        case Less:
            return "<";
        case Greater:
            return ">";
        case LessEq:
            return "<=";
        case GreaterEq:
            return ">=";
        default:
            return {};
        }
    }

    void noteOperator(const SyntaxNodeView& node, const SyntaxNodeView& operand)
    {
        if (facts == nullptr)
        {
            return;
        }
        if (auto found = facts->calls.extract(nodeKey(node)))
        {
            facts->operators[nodeKey(operand)] = std::move(found.mapped());
        }
    }

    std::optional<TypePtr> applyOperator(
        const TypePtr& left, SyntaxKind kind, const SyntaxNodeView& operand, const SyntaxNodeView& node)
    {
        const TypePtr receiver = refined(stripReferences(left));
        const std::string_view name = operatorMethod(kind);
        if (!receiver || name.empty() || !(receiver->kind == TypeKind::Named || receiver->kind == TypeKind::Parameter))
        {
            return std::nullopt;
        }
        const std::string key = nameKey(name);
        if (receiver->kind == TypeKind::Named)
        {
            if (const FunctionInfo* method = declarations.method(receiver->decl, "", key))
            {
                const TypePtr result = callFunction(*method, node, {operand}, receiver, true, unknownType());
                noteOperator(node, operand);
                return result;
            }
        }
        if (const std::optional<TraitMethod> viaTrait = traitMethod(receiver, key))
        {
            const TypePtr result = callFunction(
                *viaTrait->function, node, {operand}, receiver, true, unknownType(), viaTrait->substitution);
            noteOperator(node, operand);
            return result;
        }
        if (rigidParameter(receiver))
        {
            reportMissingOperator(receiver, operatorSign(kind), operatorTrait(kind), node);
        }
        else if (receiver->kind == TypeKind::Named)
        {
            reportMissingTrait(receiver, operatorSign(kind), operatorTrait(kind), node);
        }
        infer(operand, unknownType());
        return unknownType();
    }

    TypePtr inferBinary(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const std::vector<SyntaxNodeView> operands = node.nodes();
        if (operands.empty())
        {
            return unknownType();
        }
        const std::vector<SyntaxToken> operators = node.tokens();
        const TypePtr hint = expected && isNumeric(expected) ? expected : unknownType();
        const size_t constant = literalDepth == 0 ? literalOperands(node) : 0;
        const bool grouped = constant > 1 && constant < operands.size();
        if (grouped)
        {
            if (!settledLiterals.contains(nodeKey(node)))
            {
                pendingLiterals.insert_or_assign(nodeKey(node), LiteralSite{node, constant});
            }
            ++literalDepth;
        }
        TypePtr left = infer(operands.front(), hint);
        for (size_t index = 1; index < operands.size(); ++index)
        {
            const SyntaxKind kind = index - 1 < operators.size() ? operators[index - 1].kind : Plus;
            if (grouped && index == constant)
            {
                --literalDepth;
            }
            const bool untyped = literalKind(valueOf(left));
            left = combine(left, kind, operands[index], hint, node);
            if (untyped && grouped && index >= constant)
            {
                settleLiteral(node, left);
            }
            else if (untyped && !grouped)
            {
                settleLiteral(operands[index - 1], left);
            }
        }
        return left;
    }

    static bool integerOperator(SyntaxKind kind)
    {
        return kind == Amp || kind == KwBitOr || kind == KwBitXor || kind == PlusPercent || kind == MinusPercent
            || kind == StarPercent;
    }

    TypePtr combine(const TypePtr& left, SyntaxKind kind, const SyntaxNodeView& operand, const TypePtr& hint,
        const SyntaxNodeView& node)
    {
        if (const std::optional<TypePtr> applied = applyOperator(left, kind, operand, node))
        {
            return *applied;
        }
        const TypePtr first = valueOf(left);
        if (kind == PlusQuestion || kind == MinusQuestion || kind == StarQuestion)
        {
            return checkedArithmetic(first, operand, hint);
        }
        if (first && first->kind == TypeKind::Vector)
        {
            return vectorArithmetic(first, kind, operand);
        }
        const bool shift = kind == Shl || kind == Shr;
        if (first && concrete(first) && !isNumeric(first) && !literalKind(first))
        {
            reportMissingTrait(first, operatorSign(kind), operatorTrait(kind), node);
            if (operatorTrait(kind).empty())
            {
                expectInteger(first, node);
            }
        }
        const TypePtr anchor = isNumeric(first) ? first : hint;
        const TypePtr second = valueOf(infer(operand, shift ? unknownType() : anchor));
        if (second && second->kind == TypeKind::Vector && !shift && (isNumeric(first) || literalKind(first)))
        {
            if (kind == Star)
            {
                requireCompatible(first, second->inner, node);
            }
            else
            {
                expectCompatible(first, second, node.nodes().front(), SyntaxNodeView());
            }
            return second;
        }
        if (shift || integerOperator(kind))
        {
            expectInteger(first, node);
            expectInteger(second, operand);
        }
        if (!shift && isNumeric(first) && isNumeric(second) && first->builtin != second->builtin)
        {
            reportConversion(first, second, operand);
        }
        else if (!shift && (isNumeric(first) || literalKind(first)) && concrete(second)
            && ((!isNumeric(second) && !literalKind(second)) || fractionalIntoInteger(first, second)))
        {
            expectCompatible(second, first, operand, SyntaxNodeView());
        }
        if (literalKind(first))
        {
            return shift ? first : second;
        }
        return isNumeric(first) ? first : unknownType();
    }

    static bool fractionalIntoInteger(const TypePtr& first, const TypePtr& second)
    {
        return first && second
            && ((first->kind == TypeKind::Integer && second->kind == TypeKind::LiteralFloat)
                || (first->kind == TypeKind::LiteralFloat && second->kind == TypeKind::Integer));
    }

    TypePtr checkedArithmetic(const TypePtr& first, const SyntaxNodeView& operand, const TypePtr& hint)
    {
        const auto unwrapped = [&](const TypePtr& type)
        { return type && type->kind == TypeKind::Optional ? valueOf(type->inner) : type; };
        const TypePtr left = unwrapped(first);
        const TypePtr right = unwrapped(valueOf(infer(operand, isNumeric(left) ? left : hint)));
        expectInteger(left, operand);
        expectInteger(right, operand);
        if (isNumeric(left) && isNumeric(right) && left->builtin != right->builtin)
        {
            reportConversion(left, right, operand);
        }
        const TypePtr value = isNumeric(left) ? left : right;
        return optionalOf(settled(value));
    }

    TypePtr vectorArithmetic(const TypePtr& vector, SyntaxKind kind, const SyntaxNodeView& operand)
    {
        const TypePtr right = valueOf(infer(operand, vector->inner));
        if (right && right->kind == TypeKind::Vector)
        {
            expectCompatible(right, vector, operand, SyntaxNodeView());
        }
        else if (kind == Star || kind == Slash)
        {
            expectCompatible(right, vector->inner, operand, SyntaxNodeView());
        }
        else
        {
            expectCompatible(right, vector, operand, SyntaxNodeView());
        }
        return vector;
    }

    void reportConversion(const TypePtr& left, const TypePtr& right, const SyntaxNodeView& operand)
    {
        reportNode(304, operand,
            "`" + show(left) + say("` и `", "` and `") + show(right)
                + say("` — разные типы, а неявных преобразований нет: напишите `",
                    "` are different types and there are no implicit conversions: write `")
                + text(operand) + " как " + show(left) + "`");
    }

    void inferComparison(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> operands = node.nodes();
        if (operands.size() < 2)
        {
            return;
        }
        const TypePtr left = infer(operands[0], unknownType());
        const TypePtr first = valueOf(left);
        const TypePtr right = infer(operands[1], literalKind(first) ? unknownType() : first);
        const TypePtr second = valueOf(right);
        if (literalKind(first))
        {
            settleLiteral(operands[0], second);
        }
        if (isNumeric(first) && isNumeric(second) && first->builtin != second->builtin)
        {
            reportConversion(first, second, operands[1]);
        }
        else if (concrete(first) && concrete(second) && !compatible(second, first) && !compatible(first, second))
        {
            expectCompatible(second, first, operands[1], SyntaxNodeView());
        }
        const TypePtr receiver = refined(stripReferences(left));
        const std::vector<SyntaxToken> operators = node.tokens();
        const SyntaxKind kind = operators.empty() ? EqEq : operators.front().kind;
        const std::string_view trait = operatorTrait(kind);
        if (rigidParameter(receiver) && !trait.empty() && !boundedByKey(receiver, trait))
        {
            reportMissingOperator(receiver, operatorSign(kind), trait, node);
        }
        if (receiver && receiver->kind == TypeKind::Named && !trait.empty() && concrete(receiver)
            && !implementsKey(receiver, trait))
        {
            reportMissingTrait(receiver, operatorSign(kind), trait, node);
        }
    }

    void checkMembership(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        std::vector<TypePtr> operands;
        for (const SyntaxNodeView& child : parts)
        {
            operands.push_back(infer(child, unknownType()));
        }
        if (parts.size() != 2)
        {
            return;
        }
        const TypePtr value = valueOf(operands.front());
        const TypePtr collection = valueOf(operands.back());
        if (parts.back().kind() == RangeExpr)
        {
            for (const SyntaxNodeView& bound : parts.back().nodes())
            {
                settleLiteral(bound, value);
                settleLiteral(parts.front(), seen(bound));
                const TypePtr limit = valueOf(seen(bound));
                if (isNumeric(value) && isNumeric(limit) && value->builtin != limit->builtin)
                {
                    reportConversion(value, limit, bound);
                }
            }
            return;
        }
        if (!collection || (collection->kind != TypeKind::Array && collection->kind != TypeKind::Slice))
        {
            return;
        }
        const TypePtr element = valueOf(collection->inner);
        settleLiteral(parts.front(), element);
        if (isNumeric(value) && isNumeric(element) && value->builtin != element->builtin)
        {
            reportConversion(element, value, parts.front());
        }
    }

    void expectUnsafe(const SyntaxNodeView& node, const std::string& operation)
    {
        if (unsafeDepth == 0)
        {
            reportNode(601, node, operation + say(" — только в `опасно`", " is allowed only in `опасно`"));
        }
    }

    TypePtr inferPrefix(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.empty())
        {
            return unknownType();
        }
        const SyntaxNodeView operand = parts.front();
        if (node.hasToken(KwTry))
        {
            return inferTry(node, operand);
        }
        if (node.hasToken(KwComptime) && evaluator && openComptime == 0 && !referencesLocals(operand))
        {
            evaluator->evaluateValue(operand, module);
            reportExhaustion(operand);
        }
        if (node.hasToken(Minus))
        {
            if (operand.kind() == Literal && operand.token(Integer) && expected && expected->kind == TypeKind::Integer)
            {
                if (facts != nullptr)
                {
                    facts->types[nodeKey(operand)] = expected;
                }
                return expected;
            }
            const TypePtr value = infer(operand, expected);
            return negated(value, node);
        }
        if (node.hasToken(KwUnsafe))
        {
            ++unsafeDepth;
            const TypePtr inner = infer(operand, expected);
            --unsafeDepth;
            return inner;
        }
        if (node.hasToken(Star))
        {
            const TypePtr inner = infer(operand, unknownType());
            if (inner && inner->kind == TypeKind::Pointer)
            {
                expectUnsafe(node, say("разыменование сырого указателя", "dereferencing a raw pointer"));
            }
            return inner && (inner->kind == TypeKind::Reference || inner->kind == TypeKind::Pointer) ? inner->inner
                                                                                                     : unknownType();
        }
        if (node.hasToken(KwBitNot))
        {
            const TypePtr value = infer(operand, expected);
            expectInteger(value, operand);
            return valueOf(value);
        }
        return infer(operand, expected);
    }

    TypePtr negated(const TypePtr& value, const SyntaxNodeView& node)
    {
        const TypePtr receiver = refined(stripReferences(value));
        if (!receiver || isNumeric(receiver) || receiver->kind == TypeKind::LiteralInteger
            || receiver->kind == TypeKind::LiteralFloat || receiver->kind == TypeKind::Vector)
        {
            return value;
        }
        if (receiver->kind == TypeKind::Named || receiver->kind == TypeKind::Parameter)
        {
            if (const FunctionInfo* method =
                    receiver->kind == TypeKind::Named ? declarations.method(receiver->decl, "", "отрицать") : nullptr)
            {
                return callFunction(*method, node, {}, receiver, true, unknownType());
            }
            if (const std::optional<TraitMethod> viaTrait = traitMethod(receiver, "отрицать"))
            {
                return callFunction(
                    *viaTrait->function, node, {}, receiver, true, unknownType(), viaTrait->substitution);
            }
        }
        if (rigidParameter(receiver))
        {
            reportMissingOperator(receiver, "-", "Отрицание", node);
        }
        else
        {
            reportMissingTrait(receiver, "-", "Отрицание", node);
        }
        return unknownType();
    }

    TypePtr inferTry(const SyntaxNodeView& node, const SyntaxNodeView& operand)
    {
        const TypePtr value = infer(operand, unknownType());
        const std::optional<SyntaxToken> keyword = node.token(KwTry);
        if (functions.empty() || !keyword)
        {
            return unknownType();
        }
        const FunctionScope& function = functions.back();
        const uint32_t length = static_cast<uint32_t>(keyword->text.size());
        if (isKnown(function.result) && !isResultType(function.result))
        {
            report(308, keyword->offset, length,
                say("`попытка` допустима только в функции, возвращающей `Итог`, а `",
                    "`попытка` is allowed only in a function returning `Итог`, but `")
                    + function.name + say("` возвращает `", "` returns `") + show(function.result) + "`");
            return isResultType(value) ? settled(value->arguments[0]) : unknownType();
        }
        if (!isResultType(value) && concrete(stripReferences(value)))
        {
            report(322, keyword->offset, length,
                say("`попытка` применяют к `Итог`, а здесь значение типа `",
                    "`попытка` applies to `Итог`, but the value has type `")
                    + show(value) + "`");
            return unknownType();
        }
        if (!isResultType(value) || value->arguments.size() < 2)
        {
            return unknownType();
        }
        const TypePtr error = value->arguments[1];
        if (isResultType(function.result) && function.result->arguments.size() >= 2 && isKnown(error)
            && isKnown(function.result->arguments[1]) && !sameType(error, function.result->arguments[1]))
        {
            checkWrap(error, function.result->arguments[1], *keyword);
        }
        return value->arguments[0];
    }

    void checkWrap(const TypePtr& error, const TypePtr& target, const SyntaxToken& keyword)
    {
        size_t wrappers = 0;
        if (target->kind == TypeKind::Named && target->decl->kind == DeclKind::Enum)
        {
            for (const VariantDecl& variant : target->decl->variants)
            {
                const std::vector<TypePtr> payload = variantPayload(target, variant.key);
                wrappers += payload.size() == 1 && sameType(payload.front(), error) ? 1 : 0;
            }
        }
        if (wrappers == 1)
        {
            return;
        }
        std::vector<ReportNote> notes;
        if (target->kind == TypeKind::Named && target->decl->module == &module)
        {
            notes.push_back(ReportNote{target->decl->nameOffset, target->decl->nameLength,
                say("тип ошибки функции объявлен здесь", "the function's error type is declared here")});
        }
        report(309, keyword.offset, static_cast<uint32_t>(keyword.text.size()),
            say("ошибку типа `", "an error of type `") + show(error)
                + say("` нечем обернуть: в `", "` cannot be wrapped: `") + show(target)
                + (wrappers == 0
                        ? say("` нет варианта с такой нагрузкой", "` has no variant with such a payload")
                        : say("` несколько вариантов с такой нагрузкой", "` has several variants with such a payload")),
            std::move(notes));
    }

    TypePtr inferIndex(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.size() < 2)
        {
            return unknownType();
        }
        const TypePtr receiver = stripReferences(infer(parts[0], unknownType()));
        const bool builtinSequence =
            receiver && (receiver->kind == TypeKind::Slice || receiver->kind == TypeKind::Array);
        if (builtinSequence && parts[1].kind() == RangeExpr)
        {
            for (const SyntaxNodeView& bound : parts[1].nodes())
            {
                expectSize(infer(bound, builtinType("разм")), bound);
            }
        }
        else if (builtinSequence)
        {
            expectSize(infer(parts[1], builtinType("разм")), parts[1]);
        }
        else
        {
            infer(parts[1], unknownType());
        }
        if (receiver && receiver->kind == TypeKind::Str)
        {
            const std::string base = text(parts[0]);
            const std::string position = text(parts[1]);
            reportNode(314, node,
                say("строку не индексируют: байт даёт `", "strings are not indexed: a byte is `") + base + ".байты()["
                    + position + say("]`, символы и графемы — `", "]`, characters and graphemes are `") + base
                    + say(".символы()` и `", ".символы()` and `") + base + ".графемы()`");
            return unknownType();
        }
        if (receiver && (receiver->kind == TypeKind::Slice || receiver->kind == TypeKind::Array))
        {
            if (parts[1].kind() == RangeExpr)
            {
                auto slice = std::make_shared<Type>();
                slice->kind = TypeKind::Slice;
                slice->mutableAccess = mutablePlace(parts[0]);
                slice->inner = receiver->inner;
                return slice;
            }
            return receiver->inner;
        }
        const TypePtr owner = refined(receiver);
        if (owner && (owner->kind == TypeKind::Named || owner->kind == TypeKind::Parameter))
        {
            if (const std::optional<TraitMethod> viaTrait = traitMethod(owner, "элемент"))
            {
                return stripReferences(callFunction(
                    *viaTrait->function, node, {parts[1]}, owner, true, unknownType(), viaTrait->substitution));
            }
        }
        if (rigidParameter(owner))
        {
            reportMissingOperator(owner, "[]", "Индексация", node);
        }
        else
        {
            reportMissingTrait(owner, "[]", "Индексация", node);
        }
        return unknownType();
    }

    TypePtr inferLiteral(const SyntaxNodeView& node)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        if (parts.empty())
        {
            return unknownType();
        }
        TypePtr type = resolveType(parts.front(), typeContext);
        if (parts.front().kind() == ArrayType && type->kind == TypeKind::Array)
        {
            return checkArrayLiteral(node, type, {parts.begin() + 1, parts.end()});
        }
        const std::vector<SyntaxNodeView> elements(parts.begin() + 1, parts.end());
        if (type && type->kind == TypeKind::Vector)
        {
            checkVectorLiteral(node, type, elements);
        }
        else if (type && type->kind == TypeKind::Named && type->decl->kind == DeclKind::Struct && type->builtin.empty())
        {
            checkStructLiteral(node, type, elements);
        }
        else
        {
            for (const SyntaxNodeView& element : elements)
            {
                for (const SyntaxNodeView& value : element.nodes())
                {
                    infer(value, unknownType());
                }
            }
        }
        return type;
    }

    TypePtr checkArrayLiteral(
        const SyntaxNodeView& node, const TypePtr& type, const std::vector<SyntaxNodeView>& elements)
    {
        size_t count = 0;
        for (const SyntaxNodeView& element : elements)
        {
            for (const SyntaxNodeView& value : element.nodes())
            {
                expectCompatible(infer(value, type->inner), type->inner, value, SyntaxNodeView());
                ++count;
            }
        }
        if (type->builtin.empty())
        {
            auto sized = std::make_shared<Type>(*type);
            sized->builtin = std::to_string(count);
            return sized;
        }
        const bool numeric =
            std::all_of(type->builtin.begin(), type->builtin.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (numeric && type->builtin != std::to_string(count))
        {
            reportNode(327, node,
                say("у `", "`") + show(type) + say("` элементов: ", "` has ") + type->builtin
                    + say(", а значений: ", " element(s), but ") + std::to_string(count)
                    + say("", " value(s) were given"));
        }
        return type;
    }

    void checkVectorLiteral(
        const SyntaxNodeView& node, const TypePtr& type, const std::vector<SyntaxNodeView>& elements)
    {
        size_t count = 0;
        for (const SyntaxNodeView& element : elements)
        {
            for (const SyntaxNodeView& value : element.nodes())
            {
                expectCompatible(infer(value, type->inner), type->inner, value, SyntaxNodeView());
                ++count;
            }
        }
        const bool sized = !type->builtin.empty()
            && std::all_of(type->builtin.begin(), type->builtin.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (sized && count != static_cast<size_t>(std::stoul(type->builtin)))
        {
            reportNode(327, node,
                say("у `", "`") + show(type) + say("` компонент: ", "` has ") + type->builtin
                    + say(", а значений: ", " component(s), but ") + std::to_string(count)
                    + say("", " value(s) were given"));
        }
    }

    void checkStructLiteral(
        const SyntaxNodeView& node, const TypePtr& type, const std::vector<SyntaxNodeView>& elements)
    {
        const std::vector<FieldDecl>& fields = type->decl->fields;
        const auto indexOf = [&](const std::string& key) -> std::optional<size_t>
        {
            for (size_t index = 0; index < fields.size(); ++index)
            {
                if (fields[index].key == key)
                {
                    return index;
                }
            }
            return std::nullopt;
        };
        std::vector<bool> given(fields.size());
        size_t positional = 0;
        bool complete = true;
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
                target = indexOf(nameKey((label ? label : shorthand)->text));
            }
            if (label && !target)
            {
                report(320, label->offset, static_cast<uint32_t>(label->text.size()),
                    say("у типа `", "type `") + show(type) + say("` нет поля `", "` has no field `")
                        + normalizedName(label->text) + "`");
                complete = false;
            }
            if (!label && !target)
            {
                while (positional < fields.size() && given[positional])
                {
                    ++positional;
                }
                if (positional < fields.size())
                {
                    target = positional;
                }
                else
                {
                    reportNode(327, element,
                        say("в литерале `", "the `") + type->decl->display
                            + say("` значений больше, чем полей", "` literal has more values than fields"));
                }
            }
            if (target && given[*target])
            {
                reportNode(327, element,
                    say("поле `", "field `") + fields[*target].display + say("` задано дважды", "` is given twice"));
            }
            TypePtr expected = unknownType();
            if (target)
            {
                given[*target] = true;
                expected = resolveType(fields[*target].type, contextFor(type));
            }
            expectCompatible(infer(values.front(), expected), expected, values.front(), SyntaxNodeView());
        }
        std::string missing;
        for (size_t index = 0; index < fields.size(); ++index)
        {
            if (!given[index])
            {
                missing += (missing.empty() ? "`" : ", `") + fields[index].display + "`";
            }
        }
        if (complete && !missing.empty())
        {
            reportNode(327, node,
                say("в литерале `", "the `") + type->decl->display
                    + say("` не заданы поля ", "` literal misses fields ") + missing);
        }
    }

    TypePtr inferMatch(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const std::vector<SyntaxNodeView> parts = node.nodes();
        TypePtr scrutinee = unknownType();
        TypePtr result = expected && isKnown(expected) ? expected : unknownType();
        const bool used = !discarded.contains(node.offset());
        bool mutableScrutinee = false;
        std::vector<std::pair<SyntaxNodeView, TypePtr>> yielded;
        const auto yield = [&](const SyntaxNodeView& value)
        {
            if (value.kind() == MatchExpr && !used)
            {
                discarded.insert(value.offset());
            }
            const TypePtr type = infer(value, result);
            yielded.emplace_back(value, type);
            if (type->kind == TypeKind::Never || !isKnown(type))
            {
                return;
            }
            if (!isKnown(result) || (literalKind(result) && !literalKind(type) && compatible(result, type)))
            {
                result = type;
            }
        };
        for (const SyntaxNodeView& part : parts)
        {
            if (part.kind() != MatchArm)
            {
                scrutinee = infer(part, unknownType());
                mutableScrutinee = mutablePlace(part);
                continue;
            }
            scopes.emplace_back();
            const std::vector<SyntaxNodeView> arm = part.nodes();
            for (size_t index = 0; index < arm.size(); ++index)
            {
                if (index == 0)
                {
                    bindPattern(arm[index], scrutinee, mutableScrutinee);
                }
                else if (arm[index].kind() == Block)
                {
                    checkBlock(arm[index]);
                }
                else if (arm[index].kind() == ExprStmt && index + 1 == arm.size() && !arm[index].nodes().empty())
                {
                    yield(arm[index].nodes().front());
                }
                else if (index + 1 == arm.size() && isExpressionKind(arm[index]))
                {
                    yield(arm[index]);
                }
                else if (isExpressionKind(arm[index]))
                {
                    expectCondition(arm[index]);
                }
                else
                {
                    checkStatement(arm[index]);
                }
            }
            scopes.pop_back();
        }
        checkCoverageOf(node, scrutinee);
        if (!used)
        {
            for (const auto& [value, type] : yielded)
            {
                if (value.kind() != MatchExpr)
                {
                    expectConsumed(value, type);
                }
            }
        }
        if (!isKnown(result))
        {
            const bool valueless = std::all_of(yielded.begin(), yielded.end(),
                [](const auto& value) { return value.second->kind == TypeKind::Never; });
            if (valueless)
            {
                result = completes(node) ? builtinType("пусто") : builtinType("никогда");
            }
        }
        result = settled(result);
        if (used)
        {
            for (const auto& [value, type] : yielded)
            {
                expectCompatible(type, result, value, SyntaxNodeView());
            }
        }
        return result;
    }

    void checkCoverageOf(const SyntaxNodeView& node, const TypePtr& scrutinee)
    {
        std::vector<ArmPattern> arms;
        for (const SyntaxNodeView& part : node.nodes())
        {
            if (part.kind() == MatchArm && !part.nodes().empty())
            {
                arms.push_back(ArmPattern{part.nodes().front(), part.hasToken(KwIf)});
            }
        }
        const Coverage coverage =
            checkCoverage(arms, scrutinee, [this](const TypePtr& type) { return patternConstructors(type); });
        if (coverage.missing)
        {
            if (facts != nullptr)
            {
                facts->partialMatches.insert(nodeKey(node));
            }
            const std::optional<SyntaxToken> keyword = node.token(KwMatch);
            report(301, keyword->offset, static_cast<uint32_t>(keyword->text.size()),
                say("`выбор` перебирает не все значения: нет ветви для `",
                    "`выбор` does not cover all values: no arm for `")
                    + *coverage.missing + "`");
        }
        for (const SyntaxNodeView& pattern : coverage.unreachable)
        {
            reportNode(302, pattern,
                say("ветвь недостижима: все её значения разбирают ветви выше",
                    "unreachable arm: all its values are matched by the arms above"));
        }
    }

    std::optional<std::vector<PatternConstructor>> patternConstructors(const TypePtr& type)
    {
        const TypePtr stripped = stripReferences(type);
        if (!stripped)
        {
            return std::nullopt;
        }
        switch (stripped->kind)
        {
        case TypeKind::Optional:
            return std::vector<PatternConstructor>{
                {nameKey("Есть"), "Есть", {std::string()}, {stripped->inner ? stripped->inner : unknownType()}},
                {nameKey("Ничего"), "Ничего", {}, {}},
            };
        case TypeKind::Bool:
            return std::vector<PatternConstructor>{{"да", "да", {}, {}}, {"нет", "нет", {}, {}}};
        case TypeKind::Tuple:
            return std::vector<PatternConstructor>{
                {"()", "()", std::vector<std::string>(stripped->arguments.size()), stripped->arguments}};
        case TypeKind::Named:
            break;
        default:
            return std::nullopt;
        }
        const TypeDecl& decl = *stripped->decl;
        if (decl.kind == DeclKind::Enum)
        {
            std::vector<PatternConstructor> constructors;
            for (const VariantDecl& variant : decl.variants)
            {
                constructors.push_back(
                    {variant.key, variant.display, variant.labels, variantPayload(stripped, variant.key)});
            }
            return constructors;
        }
        if (decl.kind != DeclKind::Struct || decl.fields.empty())
        {
            return std::nullopt;
        }
        PatternConstructor constructor{decl.key, decl.display, {}, {}};
        const TypeContext context = contextFor(stripped);
        for (const FieldDecl& field : decl.fields)
        {
            constructor.labels.push_back(field.key);
            constructor.types.push_back(resolveType(field.type, context));
        }
        return std::vector<PatternConstructor>{constructor};
    }

    static bool isExpressionKind(const SyntaxNodeView& node)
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
        case Block:
            return false;
        default:
            return true;
        }
    }

    void checkClosureCompletion(const SyntaxNodeView& node, const TypePtr& result, const SyntaxNodeView& body)
    {
        const std::optional<SyntaxToken> keyword = node.token(KwFn);
        if (!keyword || !concrete(result) || result->kind == TypeKind::Void || !completes(body))
        {
            return;
        }
        report(328, keyword->offset, static_cast<uint32_t>(keyword->text.size()),
            say("замыкание не на всех путях возвращает `", "the closure does not return `") + show(result)
                + say("`: выполнение доходит до конца тела без `возврат`",
                    "` on every path: execution reaches the end of the body without `возврат`"));
    }

    TypePtr inferClosure(const SyntaxNodeView& node, const TypePtr& expected)
    {
        const TypePtr wanted = stripReferences(expected);
        const TypePtr signature = wanted && wanted->kind == TypeKind::Function ? wanted : nullptr;
        scopes.emplace_back();
        FunctionScope closure;
        closure.result = signature && signature->inner ? signature->inner : unknownType();
        closure.checkResult = signature != nullptr;
        closure.name = functions.empty() ? std::string() : functions.back().name;
        closure.nameOffset = functions.empty() ? 0 : functions.back().nameOffset;
        closure.nameLength = functions.empty() ? 0 : functions.back().nameLength;
        closure.open = !functions.empty() && functions.back().open;
        auto type = std::make_shared<Type>();
        type->kind = TypeKind::Function;
        size_t index = 0;
        bool afterArrow = false;
        bool afterFatArrow = false;
        std::vector<SyntaxNodeView> bodies;
        node.forEachChild([&](const SyntaxNodeView& child, const std::optional<SyntaxToken>& token)
        {
            if (token)
            {
                afterArrow = afterArrow || token->kind == Arrow;
                afterFatArrow = afterFatArrow || token->kind == FatArrow;
                return;
            }
            if (child.kind() == FunctionParam)
            {
                const std::optional<SyntaxToken> name = child.token(Identifier);
                const std::vector<SyntaxNodeView> parts = child.nodes();
                TypePtr declared = unknownType();
                if (!parts.empty())
                {
                    declared = resolveType(parts.back(), typeContext);
                }
                else if (signature && index < signature->arguments.size())
                {
                    declared = signature->arguments[index];
                }
                if (name && child.hasToken(Colon))
                {
                    bind(*name, declared, child.hasToken(KwMut));
                }
                type->arguments.push_back(declared);
                ++index;
                return;
            }
            if (child.kind() == Block || afterFatArrow)
            {
                bodies.push_back(child);
                return;
            }
            if (afterArrow)
            {
                closure.result = resolveType(child, typeContext);
                closure.checkResult = true;
            }
        });
        functions.push_back(closure);
        TypePtr result = closure.result;
        for (const SyntaxNodeView& body : bodies)
        {
            if (body.kind() == Block)
            {
                checkBlock(body);
                if (closure.checkResult)
                {
                    checkClosureCompletion(node, closure.result, body);
                }
                else
                {
                    const TypePtr returned = functions.back().returned;
                    result = returned ? returned : builtinType(completes(body) ? "пусто" : "никогда");
                }
                continue;
            }
            const TypePtr value = infer(body, closure.result);
            if (closure.checkResult)
            {
                expectCompatible(value, closure.result, body, SyntaxNodeView());
            }
            if (!isKnown(result))
            {
                result = settled(value);
            }
        }
        functions.pop_back();
        scopes.pop_back();
        type->inner = result ? result : unknownType();
        return referenceTo(type, false);
    }

    struct TraitMethod
    {
        const FunctionInfo* function = nullptr;
        std::map<std::string, TypePtr> substitution;
    };

    static bool scalar(const TypePtr& type)
    {
        return type->kind == TypeKind::Integer || type->kind == TypeKind::Float || type->kind == TypeKind::Bool
            || type->kind == TypeKind::Char || type->kind == TypeKind::Str;
    }

    TypePtr implTraitType(const ImplInfo& impl, const TypePtr& receiver) const
    {
        std::vector<SyntaxNodeView> parts;
        for (const SyntaxNodeView& child : impl.node.nodes())
        {
            if (child.kind() != Attribute && child.kind() != ComptimeParamList && child.kind() != MethodList)
            {
                parts.push_back(child);
            }
        }
        Checker& self = const_cast<Checker&>(*this);
        if (parts.size() < 2 || impl.module == nullptr)
        {
            return namedType(impl.trait, {});
        }
        TypeContext context{impl.module, {}, nullptr, {}};
        std::map<uint64_t, std::string> keys;
        if (const SyntaxNodeView list = impl.node.node(ComptimeParamList))
        {
            for (const SyntaxNodeView& parameter : list.nodes())
            {
                if (const std::optional<SyntaxToken> name = parameter.token(Identifier))
                {
                    const TypePtr placeholder = self.placeholderType(normalizedName(name->text));
                    context.substitution[nameKey(name->text)] = placeholder;
                    keys[placeholder->placeholder] = nameKey(name->text);
                }
            }
        }
        std::map<std::string, SyntaxNodeView> sources;
        self.unify(
            self.resolveType(parts[1], context), receiver, keys, context.substitution, sources, SyntaxNodeView());
        for (const auto& [placeholder, key] : keys)
        {
            if (context.substitution[key]->placeholder == placeholder)
            {
                context.substitution[key] = unknownType();
            }
        }
        const TypePtr trait = self.resolveType(parts[0], context);
        return trait && trait->kind == TypeKind::Named && trait->decl == impl.trait ? trait : namedType(impl.trait, {});
    }

    std::vector<TypePtr> implementedTraits(const TypePtr& receiver) const
    {
        std::vector<TypePtr> traits;
        const bool named = receiver->kind == TypeKind::Named;
        for (const ImplInfo& impl : declarations.impls)
        {
            if (impl.trait != nullptr
                && (named ? impl.target == receiver->decl
                          : impl.target == nullptr && impl.builtinTarget == receiver->builtin))
            {
                traits.push_back(implTraitType(impl, receiver));
            }
        }
        if (!named && declarations.prelude != nullptr)
        {
            for (const std::string_view core : {"Равенство", "Сравнение", "Показ", "Хеширование"})
            {
                const Entry* entry = declarations.lookup(declarations.prelude, std::string(core));
                if (entry != nullptr && entry->kind == EntryKind::Type && implements(receiver, entry->type))
                {
                    traits.push_back(namedType(entry->type, {}));
                }
            }
        }
        return traits;
    }

    bool concrete(const TypePtr& type) const
    {
        const bool opaqueUnique = type && type->kind == TypeKind::Named && type->decl->key == "Уник"
            && type->decl->module == declarations.prelude && !unwrapUnique(type);
        return type && !opaqueUnique && openComptime == 0 && !opaque(type) && type->kind != TypeKind::Parameter
            && type->kind != TypeKind::Never && !(type->kind == TypeKind::Named && type->builtin == DYN_MARK)
            && !containsParameter(type);
    }

    bool implementsKey(const TypePtr& type, std::string_view key) const
    {
        const auto matches = [&](const TypePtr& trait) { return trait->decl->key == key; };
        const std::vector<TypePtr> traits = implementedTraits(type);
        return std::any_of(traits.begin(), traits.end(), matches);
    }

    std::optional<TraitMethod> traitMethod(const TypePtr& receiver, const std::string& key)
    {
        std::vector<TypePtr> traits;
        if (receiver && receiver->kind == TypeKind::Parameter)
        {
            if (const auto found = typeContext.bounds.find(receiver->builtin); found != typeContext.bounds.end())
            {
                traits = found->second;
            }
        }
        else if (receiver && receiver->kind == TypeKind::Named && receiver->builtin == DYN_MARK)
        {
            traits.push_back(receiver);
        }
        else if (receiver && (receiver->kind == TypeKind::Named || scalar(receiver)))
        {
            traits = implementedTraits(receiver);
        }
        for (const TypePtr& trait : traits)
        {
            const TypeDecl* decl = trait->decl;
            const SyntaxNodeView list = decl->node.node(SignatureList);
            if (!list)
            {
                continue;
            }
            for (const SyntaxNodeView& signature : list.nodes())
            {
                std::optional<SyntaxToken> name;
                for (const SyntaxToken& token : signature.tokens())
                {
                    if (token.kind == Identifier)
                    {
                        name = token;
                        break;
                    }
                }
                if (!name || nameKey(name->text) != key)
                {
                    continue;
                }
                TraitMethod method;
                const auto cached = traitFunctions.find(signature.offset());
                if (cached != traitFunctions.end())
                {
                    method.function = cached->second;
                }
                else
                {
                    FunctionInfo& info = traitFunctionStore.emplace_back();
                    info.key = key;
                    info.display = normalizedName(name->text);
                    info.module = decl->module;
                    info.item = signature;
                    info.signature = signature;
                    info.requiresRegion = requiresRegion(signature);
                    traitFunctions[signature.offset()] = &info;
                    method.function = &info;
                }
                const SyntaxNodeView parameters = decl->node.node(ComptimeParamList);
                const std::vector<SyntaxNodeView> declared =
                    parameters ? parameters.nodes() : std::vector<SyntaxNodeView>();
                for (size_t index = 0; index < decl->parameters.size(); ++index)
                {
                    TypePtr argument = index < trait->arguments.size() ? trait->arguments[index] : unknownType();
                    if (!isKnown(argument) && index < declared.size() && declared[index].hasToken(Eq))
                    {
                        argument = receiver;
                    }
                    method.substitution[decl->parameters[index]] = argument;
                }
                return method;
            }
        }
        return std::nullopt;
    }

    Program& program;
    SourceModule& module;
    Language language;
    std::shared_ptr<Declarations> sharedDeclarations;
    Declarations& declarations;
    Facts* facts = nullptr;
    std::vector<Report> reports;
    std::vector<std::map<std::string, LocalInfo>> scopes;
    std::deque<FunctionScope> functions;
    TypeContext typeContext;
    bool regionContext = false;
    std::set<std::string> reportedBounds;
    std::set<std::pair<const SourceModule*, uint32_t>> aliasesInProgress;
    std::unique_ptr<ComptimeEvaluator> evaluator;
    std::map<std::string, TypePtr> refinements;
    int openComptime = 0;
    uint64_t placeholderCount = 0;
    EvaluatorFactory factory;
    Instantiations ownInstantiations;
    Instantiations* instantiations = nullptr;
    const std::map<std::string, TypePtr>* instanceBindings = nullptr;
    std::map<SourceModule*, std::unique_ptr<Checker>> nested;
    std::map<const FunctionInfo*, std::set<std::pair<uint16_t, uint32_t>>> bases;
    std::set<std::pair<uint16_t, uint32_t>> reported;
    std::map<std::pair<const SourceModule*, uint32_t>, TypePtr> constantTypes;
    std::set<uint32_t> discarded;
    std::map<NodeKey, TypePtr> inferredTypes;
    std::map<NodeKey, LiteralSite> pendingLiterals;
    std::set<NodeKey> settledLiterals;
    uint32_t literalDepth = 0;
    int unsafeDepth = 0;
    bool selfMutable = false;
    bool selfReference = false;
    bool hiddenReceiver = false;
    std::set<uint32_t> diverging;
    std::map<uint32_t, bool> decisions;
    std::deque<FunctionInfo> traitFunctionStore;
    std::map<uint32_t, const FunctionInfo*> traitFunctions;
};

}

struct Typer::State
{
    State(Program& owner, SourceModule& entry, const EvaluatorFactory& chosen)
        : program(owner), factory(chosen), root(owner, entry, Language::Russian)
    {
        root.attach(chosen);
    }

    Checker& checkerFor(SourceModule* owner)
    {
        auto [found, inserted] = checkers.try_emplace(owner, nullptr);
        if (inserted)
        {
            found->second =
                std::make_unique<Checker>(program, *owner, Language::Russian, nullptr, root.shareDeclarations());
            found->second->attach(factory);
        }
        return *found->second;
    }

    Program& program;
    EvaluatorFactory factory;
    Checker root;
    std::map<SourceModule*, std::unique_ptr<Checker>> checkers;
};

Typer::Typer(Program& program, SourceModule& entry, const EvaluatorFactory& evaluators)
    : state(std::make_unique<State>(program, entry, evaluators))
{
}

Typer::~Typer() = default;

const Declarations& Typer::declarations() const
{
    return state->root.collected();
}

Facts Typer::function(const FunctionInfo& function, const std::map<std::string, TypePtr>& bindings)
{
    return state->checkerFor(function.module).record(function, bindings);
}

Facts Typer::constant(SourceModule& module, const SyntaxNodeView& item)
{
    return state->checkerFor(&module).recordConstant(item);
}

std::vector<TypePtr> Typer::fields(const TypePtr& named)
{
    return state->checkerFor(named->decl->module).fieldTypes(named);
}

std::vector<std::vector<TypePtr>> Typer::variants(const TypePtr& named)
{
    return state->checkerFor(named->decl->module).variantTypes(named);
}

bool Typer::implements(const TypePtr& named, const TypeDecl* trait)
{
    return state->checkerFor(named->decl->module).satisfies(named, trait);
}

std::vector<Report> checkTypes(
    Program& program, SourceModule& module, Language language, const EvaluatorFactory& evaluators)
{
    if (module.kind != ModuleKind::Source || !module.root || !module.syntax.empty())
    {
        return {};
    }
    Checker checker(program, module, language);
    checker.attach(evaluators);
    return checker.run();
}

}
