#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace splav::lsp
{

class Json
{
public:
    enum class Kind
    {
        Null,
        Boolean,
        Number,
        String,
        Array,
        Object,
    };

    Json() = default;
    Json(bool value);
    Json(int value);
    Json(int64_t value);
    Json(uint32_t value);
    Json(double value);
    Json(std::string value);
    Json(std::string_view value);
    Json(const char* value);

    static Json array();
    static Json object();
    static std::optional<Json> parse(std::string_view text);

    Kind kind() const;
    bool isNull() const;
    bool boolean() const;
    double number() const;
    int64_t integer() const;
    const std::string& string() const;
    const std::vector<Json>& items() const;
    const Json& at(std::string_view key) const;
    bool contains(std::string_view key) const;

    Json& set(std::string key, Json value);
    Json& push(Json value);
    std::string dump() const;

private:
    void write(std::string& into) const;

    Kind tag = Kind::Null;
    bool truth = false;
    double numeric = 0;
    std::string text;
    std::vector<Json> elements;
    std::vector<std::pair<std::string, Json>> members;
};

}
