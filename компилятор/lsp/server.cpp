#include "lsp/server.hpp"

#include "lsp/positions.hpp"

#include <string_view>

namespace splav::lsp
{

namespace
{

constexpr int METHOD_NOT_FOUND = -32601;
constexpr int SEVERITY_ERROR = 1;
constexpr int FULL_SYNC = 1;

Json positionJson(const LineIndex& index, uint32_t offset)
{
    const Position position = index.position(offset);
    return Json::object().set("line", position.line).set("character", position.character);
}

Json rangeJson(const LineIndex& index, uint32_t offset, uint32_t length)
{
    return Json::object().set("start", positionJson(index, offset)).set("end", positionJson(index, offset + length));
}

Json notification(const std::string& method, Json params)
{
    return Json::object().set("jsonrpc", "2.0").set("method", method).set("params", std::move(params));
}

Json response(const Json& id, Json result)
{
    return Json::object().set("jsonrpc", "2.0").set("id", id).set("result", std::move(result));
}

uint32_t offsetOf(const LineIndex& index, const Json& position)
{
    return index.offset(Position{static_cast<uint32_t>(position.at("line").integer()),
        static_cast<uint32_t>(position.at("character").integer())});
}

}

Server::Server(std::optional<std::filesystem::path> libraryRoot) : library(std::move(libraryRoot))
{
}

bool Server::finished() const
{
    return stopped;
}

int Server::exitCode() const
{
    return stopping ? 0 : 1;
}

std::optional<std::filesystem::path> Server::libraryFor(const std::filesystem::path& file) const
{
    return library ? library : findLibraryRoot(file.parent_path());
}

std::vector<Json> Server::handle(const Json& message)
{
    const std::string method = message.at("method").string();
    const Json& params = message.at("params");
    if (!message.contains("id"))
    {
        return notify(method, params);
    }
    const Json& id = message.at("id");
    const bool known = method == "initialize" || method == "shutdown" || method == "textDocument/hover"
        || method == "textDocument/definition" || method == "textDocument/formatting"
        || method == "textDocument/documentSymbol";
    if (!known)
    {
        Json failure = Json::object().set("code", METHOD_NOT_FOUND).set("message", "неизвестный метод " + method);
        return {Json::object().set("jsonrpc", "2.0").set("id", id).set("error", std::move(failure))};
    }
    return {response(id, answer(method, params))};
}

std::vector<Json> Server::notify(const std::string& method, const Json& params)
{
    const std::string uri = params.at("textDocument").at("uri").string();
    if (method == "textDocument/didOpen")
    {
        update(uri, params.at("textDocument").at("text").string());
        return {notification("textDocument/publishDiagnostics", diagnostics(uri))};
    }
    if (method == "textDocument/didChange" && !params.at("contentChanges").items().empty())
    {
        update(uri, params.at("contentChanges").items().back().at("text").string());
        return {notification("textDocument/publishDiagnostics", diagnostics(uri))};
    }
    if (method == "textDocument/didClose")
    {
        if (const std::optional<std::filesystem::path> file = pathFromUri(uri))
        {
            open.erase(std::filesystem::absolute(*file).lexically_normal());
        }
        analyses.erase(uri);
        return {notification(
            "textDocument/publishDiagnostics", Json::object().set("uri", uri).set("diagnostics", Json::array()))};
    }
    if (method == "exit")
    {
        stopped = true;
    }
    return {};
}

void Server::update(const std::string& uri, const std::string& text)
{
    const std::optional<std::filesystem::path> file = pathFromUri(uri);
    if (!file)
    {
        return;
    }
    const std::filesystem::path path = std::filesystem::absolute(*file).lexically_normal();
    open[path] = text;
    analyses[uri] = std::make_unique<Analysis>(path, open, libraryFor(path));
}

Analysis* Server::analysisOf(const std::string& uri)
{
    const auto found = analyses.find(uri);
    return found != analyses.end() ? found->second.get() : nullptr;
}

Json Server::diagnostics(const std::string& uri)
{
    Json list = Json::array();
    if (Analysis* analysis = analysisOf(uri))
    {
        const LineIndex index(analysis->source());
        for (const Problem& problem : analysis->problems())
        {
            Json related = Json::array();
            for (const Note& note : problem.notes)
            {
                Json location = Json::object().set("uri", uri).set("range", rangeJson(index, note.offset, note.length));
                related.push(Json::object().set("location", std::move(location)).set("message", note.text));
            }
            list.push(Json::object()
                    .set("range", rangeJson(index, problem.offset, problem.length))
                    .set("severity", SEVERITY_ERROR)
                    .set("code", problem.code)
                    .set("source", "сплав")
                    .set("message", problem.message)
                    .set("relatedInformation", std::move(related)));
        }
    }
    return Json::object().set("uri", uri).set("diagnostics", std::move(list));
}

Json Server::capabilities() const
{
    Json offered = Json::object()
                       .set("positionEncoding", "utf-16")
                       .set("textDocumentSync", FULL_SYNC)
                       .set("hoverProvider", true)
                       .set("definitionProvider", true)
                       .set("documentFormattingProvider", true)
                       .set("documentSymbolProvider", true);
    return Json::object()
        .set("capabilities", std::move(offered))
        .set("serverInfo", Json::object().set("name", "сплав"));
}

Json Server::answer(const std::string& method, const Json& params)
{
    if (method == "initialize")
    {
        return capabilities();
    }
    if (method == "shutdown")
    {
        stopping = true;
        return Json();
    }
    const std::string uri = params.at("textDocument").at("uri").string();
    Analysis* analysis = analysisOf(uri);
    if (analysis == nullptr)
    {
        return Json();
    }
    const LineIndex index(analysis->source());
    if (method == "textDocument/hover")
    {
        const std::optional<Span> span = analysis->hover(offsetOf(index, params.at("position")));
        if (!span)
        {
            return Json();
        }
        Json contents = Json::object().set("kind", "markdown").set("value", "```splav\n" + span->text + "\n```");
        return Json::object()
            .set("contents", std::move(contents))
            .set("range", rangeJson(index, span->offset, span->length));
    }
    if (method == "textDocument/definition")
    {
        const std::optional<Target> target = analysis->definition(offsetOf(index, params.at("position")));
        if (!target || target->file.empty())
        {
            return Json();
        }
        const LineIndex there(target->source);
        return Json::object()
            .set("uri", uriFromPath(target->file))
            .set("range", rangeJson(there, target->offset, target->length));
    }
    if (method == "textDocument/formatting")
    {
        const std::optional<std::string> formatted = analysis->formatted();
        Json edits = Json::array();
        if (formatted && *formatted != analysis->source())
        {
            const uint32_t size = static_cast<uint32_t>(analysis->source().size());
            edits.push(Json::object().set("range", rangeJson(index, 0, size)).set("newText", *formatted));
        }
        return edits;
    }
    Json list = Json::array();
    for (const Symbol& symbol : analysis->symbols())
    {
        list.push(Json::object()
                .set("name", symbol.name)
                .set("kind", symbol.kind)
                .set("range", rangeJson(index, symbol.offset, symbol.end - symbol.offset))
                .set("selectionRange", rangeJson(index, symbol.nameOffset, symbol.nameLength)));
    }
    return list;
}

}
