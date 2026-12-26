#pragma once

#include "lsp/analysis.hpp"
#include "lsp/json.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace splav::lsp
{

class Server
{
public:
    explicit Server(std::optional<std::filesystem::path> libraryRoot);

    std::vector<Json> handle(const Json& message);
    bool finished() const;
    int exitCode() const;

private:
    std::vector<Json> notify(const std::string& method, const Json& params);
    Json answer(const std::string& method, const Json& params);
    Json capabilities() const;
    Json diagnostics(const std::string& uri);
    Analysis* analysisOf(const std::string& uri);
    void update(const std::string& uri, const std::string& text);
    std::optional<std::filesystem::path> libraryFor(const std::filesystem::path& file) const;

    std::optional<std::filesystem::path> library;
    std::map<std::filesystem::path, std::string> open;
    std::map<std::string, std::unique_ptr<Analysis>> analyses;
    bool stopping = false;
    bool stopped = false;
};

}
