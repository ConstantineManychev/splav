#include "lsp/json.hpp"
#include "lsp/positions.hpp"
#include "lsp/server.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"
#include "tests/test.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace splav;
using lsp::Json;

constexpr std::string_view PROGRAM = R"(структ Точка
{
    х: ц32
    у: ц32
}

функ сумма(точка: &Точка) -> ц32
{
    возврат точка.х + точка.у
}

функ вход()
{
    начало = Точка{ х: 1, у: 2 }
    итог = сумма(&начало)
    _ = итог
}
)";

class Session
{
public:
    Session(const std::filesystem::path& root, std::string_view name)
        : server(root / pathFromUtf8("библиотека")),
          path(root / pathFromUtf8("корпус") / pathFromUtf8("тп") / pathFromUtf8(name)), uri(lsp::uriFromPath(path))
    {
    }

    std::vector<Json> open(std::string_view text)
    {
        source = text;
        Json document = Json::object().set("uri", uri).set("text", std::string(text));
        return server.handle(Json::object()
                .set("method", "textDocument/didOpen")
                .set("params", Json::object().set("textDocument", std::move(document))));
    }

    Json ask(std::string_view method, std::string_view needle, uint32_t shift = 0)
    {
        const lsp::LineIndex index(source);
        const uint32_t offset = static_cast<uint32_t>(source.find(needle)) + shift;
        const lsp::Position position = index.position(offset);
        Json params =
            Json::object()
                .set("textDocument", Json::object().set("uri", uri))
                .set("position", Json::object().set("line", position.line).set("character", position.character));
        const std::vector<Json> replies = server.handle(
            Json::object().set("id", 1).set("method", std::string(method)).set("params", std::move(params)));
        return replies.empty() ? Json() : replies.front().at("result");
    }

    lsp::Server server;
    std::filesystem::path path;
    std::string uri;
    std::string source;
};

std::string codes(const std::vector<Json>& published)
{
    std::string result;
    for (const Json& notification : published)
    {
        for (const Json& diagnostic : notification.at("params").at("diagnostics").items())
        {
            result += diagnostic.at("code").string() + " ";
        }
    }
    return result;
}

std::string hoverText(const Json& hover)
{
    return hover.at("contents").at("value").string();
}

int64_t targetLine(const Json& location)
{
    return location.at("range").at("start").at("line").integer();
}

}

SPLAV_TEST(servesTypesAndDefinitions, "lsp: типы под курсором, переход к объявлению и символы")
{
    Session session(context.root(), "lsp-проба.спл");
    context.expectEqual(codes(session.open(PROGRAM)), std::string(), "чистый файл");
    context.expectEqual(hoverText(session.ask("textDocument/hover", "начало =")),
        std::string("```splav\nначало: Точка\n```"), "тип привязки");
    context.expectEqual(
        hoverText(session.ask("textDocument/hover", "точка.х", 11)), std::string("```splav\nц32\n```"), "тип поля");
    context.expectEqual(
        hoverText(session.ask("textDocument/hover", "х: 1")), std::string("```splav\nх: ц32\n```"), "метка поля");
    context.expectEqual(targetLine(session.ask("textDocument/definition", "сумма(&")), int64_t{6}, "функция");
    context.expectEqual(targetLine(session.ask("textDocument/definition", "Точка{")), int64_t{0}, "тип");
    context.expectEqual(targetLine(session.ask("textDocument/definition", "&начало", 1)), int64_t{13}, "привязка");
    context.expectEqual(targetLine(session.ask("textDocument/definition", "точка.у", 11)), int64_t{3}, "поле");
    const Json symbols = session.ask("textDocument/documentSymbol", "структ");
    context.expectEqual(symbols.items().size(), size_t{3}, "символы файла");
}

SPLAV_TEST(servesDiagnostics, "lsp: ошибки типов и несколько ошибок синтаксиса в недописанном коде")
{
    Session session(context.root(), "lsp-ошибки.спл");
    std::string wrong(PROGRAM);
    wrong.replace(wrong.find("сумма(&начало)"), std::string_view("сумма(&начало)").size(), "сумма(начало)");
    context.expectEqual(codes(session.open(wrong)), std::string("С0303 "), "неявная ссылка");
    std::string broken(PROGRAM);
    broken.replace(broken.find("_ = итог"), std::string_view("_ = итог").size(), "_ = (итог +");
    broken += "\nфунк недописанная()\n{\n    у = )\n}\n";
    context.expectEqual(codes(session.open(broken)), std::string("С0111 С0111 "), "две ошибки синтаксиса");
    context.expectEqual(hoverText(session.ask("textDocument/hover", "начало =")),
        std::string("```splav\nначало: Точка\n```"), "типы в недописанном коде");
}

SPLAV_TEST(servesFormatting, "lsp: форматирование и позиции в UTF-16")
{
    Session session(context.root(), "lsp-формат.спл");
    session.open("функ вход()\n{\n      _ = 1\n}\n");
    const Json edits = session.ask("textDocument/formatting", "функ");
    context.expectEqual(edits.items().size(), size_t{1}, "одна правка");
    context.expectEqual(edits.items().front().at("newText").string(), std::string("функ вход()\n{\n    _ = 1\n}\n"),
        "канонический вид");
    const lsp::LineIndex index("а = \"😀\"\nб");
    context.expectEqual(index.position(9).character, 7u, "эмодзи занимает две единицы");
    context.expectEqual(index.offset(lsp::Position{1, 0}), 12u, "начало второй строки");
    const std::optional<std::filesystem::path> path = lsp::pathFromUri(lsp::uriFromPath(session.path));
    context.expect(path.has_value() && *path == session.path, "путь с кириллицей переживает URI");
}

SPLAV_TEST(survivesBrokenDependency, "lsp: ошибка в подключённом модуле видна и не роняет проверку")
{
    Session dependency(context.root(), "lsp_зависимость.спл");
    dependency.open("откр функ ф(а: ц32)\n{\n    б = )\n}\n");
    const std::filesystem::path entry = dependency.path.parent_path() / pathFromUtf8("lsp_главный.спл");
    const std::string uri = lsp::uriFromPath(entry);
    const std::string clean = "подключить lsp_зависимость\n\nфунк вход()\n{\n}\n";
    Json document = Json::object().set("uri", uri).set("text", clean);
    const std::vector<Json> published = dependency.server.handle(Json::object()
            .set("method", "textDocument/didOpen")
            .set("params", Json::object().set("textDocument", std::move(document))));
    context.expectEqual(codes(published), std::string("С0111 "), "ошибка зависимости у подключающего файла");
}
