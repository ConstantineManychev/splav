#include "lsp/analysis.hpp"

#include "format/formatter.hpp"
#include "interp/comptime.hpp"
#include "sema/declarations.hpp"
#include "sema/memory/check.hpp"
#include "sema/names.hpp"
#include "sema/naming.hpp"

#include <algorithm>
#include <set>

namespace splav::lsp
{

namespace
{

using enum SyntaxKind;

constexpr uint16_t UNUSED_BINDING = 202;
constexpr int SYMBOL_FUNCTION = 12;
constexpr int SYMBOL_METHOD = 6;
constexpr int SYMBOL_STRUCT = 23;
constexpr int SYMBOL_ENUM = 10;
constexpr int SYMBOL_INTERFACE = 11;
constexpr int SYMBOL_CONSTANT = 14;

Problem problemFrom(const Report& report)
{
    Problem problem;
    problem.offset = report.offset;
    problem.length = report.length;
    problem.code = diagnosticCode(report.code);
    problem.message = report.message;
    for (const ReportNote& note : report.notes)
    {
        problem.notes.push_back(Note{note.offset, note.length, note.text});
    }
    return problem;
}

std::optional<SyntaxToken> nameToken(const SyntaxNodeView& node)
{
    if (node.kind() == FunctionDecl)
    {
        const SyntaxNodeView signature = node.node(Signature);
        if (!signature)
        {
            return std::nullopt;
        }
        std::optional<SyntaxToken> last;
        bool dotted = false;
        for (const SyntaxToken& token : signature.tokens())
        {
            if (token.kind == Identifier && (!last || dotted))
            {
                last = token;
                dotted = false;
            }
            dotted = dotted || token.kind == Dot;
        }
        return last;
    }
    return node.token(Identifier);
}

std::string signatureText(std::string_view source, const SyntaxNodeView& item)
{
    const SyntaxNodeView signature = item.node(Signature) ? item.node(Signature) : item;
    const std::string_view text = source.substr(signature.offset(), signature.end() - signature.offset());
    return std::string(text);
}

bool contains(const SyntaxNodeView& node, uint32_t offset)
{
    return offset >= node.offset() && offset < node.end();
}

template <typename Value>
const std::pair<const NodeKey, Value>* narrowest(const std::map<NodeKey, Value>& entries, uint32_t offset)
{
    const std::pair<const NodeKey, Value>* best = nullptr;
    for (const auto& entry : entries)
    {
        const uint32_t begin = entry.first.first;
        const uint32_t length = entry.first.second->textLength();
        if (offset >= begin && offset < begin + length
            && (best == nullptr || length < best->first.second->textLength()))
        {
            best = &entry;
        }
    }
    return best;
}

}

Analysis::Analysis(const std::filesystem::path& file, const std::map<std::filesystem::path, std::string>& open,
    const std::optional<std::filesystem::path>& library)
    : path(std::filesystem::absolute(file).lexically_normal())
{
    const auto held = open.find(path);
    original = held != open.end() ? held->second : std::string();
    program = std::make_shared<Program>(findPackageRoot(path), library);
    program->recoverFrom(path);
    for (const auto& [other, contents] : open)
    {
        program->overlay(other, contents);
    }
    check(library);
}

void Analysis::check(const std::optional<std::filesystem::path>& library)
{
    module = program->loadEntry(path);
    if (module == nullptr)
    {
        return;
    }
    if (!module->syntax.empty())
    {
        reportSyntax();
        return;
    }
    std::vector<Report> reports = resolveNames(*program, *module, Language::Russian, makeComptimeEvaluator);
    if (reportBrokenDependencies())
    {
        return;
    }
    const bool blocking =
        std::any_of(reports.begin(), reports.end(), [](const Report& report) { return report.code != UNUSED_BINDING; });
    if (!blocking)
    {
        std::vector<Report> later = checkTypes(*program, *module, Language::Russian, makeComptimeEvaluator);
        if (later.empty() && library)
        {
            const std::filesystem::path snapshots =
                library->parent_path() / std::filesystem::path(u8"модель") / std::filesystem::path(u8"заголовки");
            later = memory::checkMemory(*program, *module, snapshots, Language::Russian, makeComptimeEvaluator);
        }
        reports.insert(reports.end(), later.begin(), later.end());
    }
    for (const Report& report : reports)
    {
        found.push_back(problemFrom(report));
    }
}

void Analysis::reportSyntax()
{
    std::set<uint32_t> lines;
    for (const Diagnostic& diagnostic : module->syntax)
    {
        if (!lines.insert(positionAt(original, diagnostic.offset).line).second)
        {
            continue;
        }
        const size_t end = original.find('\n', diagnostic.offset);
        const uint32_t rest =
            static_cast<uint32_t>((end == std::string::npos ? original.size() : end) - diagnostic.offset);
        found.push_back(Problem{diagnostic.offset, diagnostic.anchorLength > 0 ? diagnostic.anchorLength : rest,
            diagnosticCode(diagnostic.code), renderMessage(diagnostic, Language::Russian), {}});
    }
}

bool Analysis::reportBrokenDependencies()
{
    const std::vector<const splav::Module*> broken = program->brokenDependencies(*module);
    for (const splav::Module* dependency : broken)
    {
        const Diagnostic& first = dependency->syntax.front();
        const uint32_t line = positionAt(dependency->source, first.offset).line;
        const uint32_t length = static_cast<uint32_t>(std::min(original.find('\n'), original.size()));
        found.push_back(Problem{0, length, diagnosticCode(first.code),
            "в модуле «" + dependency->name + "», строка " + std::to_string(line) + ": "
                + renderMessage(first, Language::Russian),
            {}});
    }
    return !broken.empty();
}

const std::vector<Problem>& Analysis::problems() const
{
    return found;
}

const std::string& Analysis::source() const
{
    return original;
}

std::vector<SyntaxNodeView> Analysis::pathTo(uint32_t offset) const
{
    std::vector<SyntaxNodeView> result;
    if (module == nullptr || !module->root)
    {
        return result;
    }
    SyntaxNodeView node(module->root.get(), 0);
    result.push_back(node);
    for (bool descended = true; descended;)
    {
        descended = false;
        for (const SyntaxNodeView& child : node.nodes())
        {
            if (contains(child, offset))
            {
                node = child;
                result.push_back(node);
                descended = true;
                break;
            }
        }
    }
    return result;
}

std::optional<SyntaxToken> Analysis::identifierAt(uint32_t offset) const
{
    const std::vector<SyntaxNodeView> path_ = pathTo(offset);
    if (path_.empty())
    {
        return std::nullopt;
    }
    for (const SyntaxToken& token : path_.back().tokens())
    {
        if (token.kind == Identifier && offset >= token.offset && offset <= token.end())
        {
            return token;
        }
    }
    return std::nullopt;
}

Analysis::Scope* Analysis::scopeAt(uint32_t offset)
{
    if (module == nullptr)
    {
        return nullptr;
    }
    if (!typer)
    {
        typer = std::make_unique<Typer>(*program, *module, makeComptimeEvaluator);
    }
    const FunctionInfo* best = nullptr;
    for (const FunctionInfo& function : typer->declarations().functions)
    {
        if (function.module == module && contains(function.item, offset)
            && (best == nullptr
                || function.item.end() - function.item.offset() < best->item.end() - best->item.offset()))
        {
            best = &function;
        }
    }
    if (best == nullptr)
    {
        return nullptr;
    }
    auto [entry, inserted] = scopes.try_emplace(best);
    if (inserted)
    {
        entry->second.function = best;
        entry->second.facts = typer->function(*best, {});
    }
    return &entry->second;
}

std::optional<Span> Analysis::hover(uint32_t offset)
{
    Scope* scope = scopeAt(offset);
    if (scope == nullptr)
    {
        return std::nullopt;
    }
    const std::optional<SyntaxToken> token = identifierAt(offset);
    if (token)
    {
        if (const std::optional<SyntaxToken> name = nameToken(scope->function->item);
            name && name->offset == token->offset)
        {
            return Span{token->offset, static_cast<uint32_t>(token->text.size()),
                signatureText(module->source, scope->function->item)};
        }
        const auto local = scope->facts.locals.find(token->offset);
        if (local != scope->facts.locals.end())
        {
            return Span{token->offset, static_cast<uint32_t>(token->text.size()),
                std::string(token->text) + ": " + typeText(local->second, module, typer->declarations().prelude)};
        }
    }
    if (const std::optional<Span> field = labelHover(*scope, offset))
    {
        return field;
    }
    const auto* typed = narrowest(scope->facts.types, offset);
    if (typed == nullptr || !isKnown(typed->second))
    {
        return std::nullopt;
    }
    return Span{typed->first.first, typed->first.second->textLength(),
        typeText(typed->second, module, typer->declarations().prelude)};
}

std::optional<Span> Analysis::labelHover(const Scope& scope, uint32_t offset) const
{
    const std::vector<SyntaxNodeView> nodes = pathTo(offset);
    const std::optional<SyntaxToken> token = identifierAt(offset);
    if (!token || nodes.size() < 2 || nodes.back().kind() != LiteralElement)
    {
        return std::nullopt;
    }
    const auto literal = scope.facts.types.find(nodeKey(nodes[nodes.size() - 2]));
    if (literal == scope.facts.types.end())
    {
        return std::nullopt;
    }
    const TypePtr type = stripReferences(literal->second);
    if (!type || type->kind != TypeKind::Named)
    {
        return std::nullopt;
    }
    const std::vector<TypePtr> fields = typer->fields(type);
    const std::string key = nameKey(token->text);
    for (size_t index = 0; index < type->decl->fields.size() && index < fields.size(); ++index)
    {
        if (type->decl->fields[index].key == key)
        {
            return Span{token->offset, static_cast<uint32_t>(token->text.size()),
                std::string(token->text) + ": " + typeText(fields[index], module, typer->declarations().prelude)};
        }
    }
    return std::nullopt;
}

std::optional<Target> Analysis::functionTarget(const FunctionInfo& function) const
{
    if (function.module == nullptr)
    {
        return std::nullopt;
    }
    return Target{function.module->path, function.module->source, function.nameOffset, function.nameLength};
}

std::optional<Target> Analysis::typeTarget(const TypeDecl& type) const
{
    if (type.module == nullptr)
    {
        return std::nullopt;
    }
    return Target{type.module->path, type.module->source, type.nameOffset, type.nameLength};
}

std::optional<Target> Analysis::fieldTarget(const TypePtr& object, const std::string& key) const
{
    TypePtr type = stripReferences(object);
    if (!type || type->kind != TypeKind::Named || type->decl->module == nullptr)
    {
        return std::nullopt;
    }
    for (const FieldDecl& field : type->decl->fields)
    {
        if (field.key == key)
        {
            return Target{type->decl->module->path, type->decl->module->source, field.offset, field.length};
        }
    }
    return std::nullopt;
}

std::optional<Target> Analysis::declarationOf(const NameFact& fact) const
{
    switch (fact.kind)
    {
    case NameKind::Local:
    {
        const uint32_t end = fact.declaration;
        uint32_t length = 0;
        while (end + length < module->source.size() && module->source[end + length] != ' '
            && std::string_view(":,)(\n=.[]{}").find(module->source[end + length]) == std::string_view::npos)
        {
            ++length;
        }
        return Target{module->path, module->source, fact.declaration, length};
    }
    case NameKind::Function:
        return fact.function != nullptr ? functionTarget(*fact.function) : std::nullopt;
    case NameKind::Constant:
        if (const std::optional<SyntaxToken> name = nameToken(fact.constant); name && fact.module != nullptr)
        {
            return Target{
                fact.module->path, fact.module->source, name->offset, static_cast<uint32_t>(name->text.size())};
        }
        return std::nullopt;
    case NameKind::Module:
        return fact.module != nullptr ? std::optional<Target>(Target{fact.module->path, fact.module->source, 0, 0})
                                      : std::nullopt;
    case NameKind::Type:
    case NameKind::Variant:
        return fact.type && fact.type->kind == TypeKind::Named ? typeTarget(*fact.type->decl) : std::nullopt;
    case NameKind::Self:
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<Target> Analysis::definition(uint32_t offset)
{
    const std::optional<SyntaxToken> token = identifierAt(offset);
    if (!token)
    {
        return std::nullopt;
    }
    const std::vector<SyntaxNodeView> nodes = pathTo(token->offset);
    Scope* scope = scopeAt(offset);
    if (scope != nullptr && !nodes.empty())
    {
        const SyntaxNodeView& inner = nodes.back();
        if (const auto name = scope->facts.names.find(nodeKey(inner)); name != scope->facts.names.end())
        {
            if (const std::optional<Target> target = declarationOf(name->second))
            {
                return target;
            }
        }
        if (inner.kind() == FieldExpr && nodes.size() > 1)
        {
            const SyntaxNodeView& outer = nodes[nodes.size() - 2];
            if (const auto call = scope->facts.calls.find(nodeKey(outer));
                outer.kind() == CallExpr && call != scope->facts.calls.end() && call->second.function != nullptr)
            {
                return functionTarget(*call->second.function);
            }
            if (!inner.nodes().empty())
            {
                const auto object = scope->facts.types.find(nodeKey(inner.nodes().front()));
                if (object != scope->facts.types.end())
                {
                    if (const std::optional<Target> field = fieldTarget(object->second, nameKey(token->text)))
                    {
                        return field;
                    }
                }
            }
        }
        if (scope->facts.locals.contains(token->offset))
        {
            return Target{module->path, module->source, token->offset, static_cast<uint32_t>(token->text.size())};
        }
    }
    if (!typer)
    {
        return std::nullopt;
    }
    const Entry* entry = typer->declarations().lookup(module, nameKey(token->text));
    if (entry == nullptr)
    {
        return std::nullopt;
    }
    if (entry->kind == EntryKind::Type && entry->type != nullptr)
    {
        return typeTarget(*entry->type);
    }
    if (entry->kind == EntryKind::Function && entry->function != nullptr)
    {
        return functionTarget(*entry->function);
    }
    if (entry->kind == EntryKind::Module && entry->target != nullptr)
    {
        return Target{entry->target->path, entry->target->source, 0, 0};
    }
    return std::nullopt;
}

std::vector<Symbol> Analysis::symbols() const
{
    std::vector<Symbol> result;
    if (module == nullptr || !module->root)
    {
        return result;
    }
    const SyntaxNodeView root(module->root.get(), 0);
    for (const SyntaxNodeView& item : root.nodes())
    {
        int kind = 0;
        switch (item.kind())
        {
        case FunctionDecl:
            kind = item.node(Signature) && item.node(Signature).hasToken(Dot) ? SYMBOL_METHOD : SYMBOL_FUNCTION;
            break;
        case StructDecl:
            kind = SYMBOL_STRUCT;
            break;
        case EnumDecl:
            kind = SYMBOL_ENUM;
            break;
        case TraitDecl:
            kind = SYMBOL_INTERFACE;
            break;
        case ConstDecl:
            kind = SYMBOL_CONSTANT;
            break;
        default:
            continue;
        }
        if (const std::optional<SyntaxToken> name = nameToken(item))
        {
            result.push_back(Symbol{std::string(name->text), kind, item.offset(), item.end(), name->offset,
                static_cast<uint32_t>(name->text.size())});
        }
    }
    return result;
}

std::optional<std::string> Analysis::formatted() const
{
    const Parse parsed = parse(original, ParseMode::Module);
    if (!parsed.diagnostics.empty())
    {
        return std::nullopt;
    }
    return format(*parsed.root);
}

}
