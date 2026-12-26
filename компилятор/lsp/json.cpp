#include "lsp/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace splav::lsp
{

namespace
{

constexpr int DEPTH_LIMIT = 128;

void writeString(std::string_view value, std::string& into)
{
    into += '"';
    for (const char symbol : value)
    {
        switch (symbol)
        {
        case '"':
            into += "\\\"";
            break;
        case '\\':
            into += "\\\\";
            break;
        case '\n':
            into += "\\n";
            break;
        case '\r':
            into += "\\r";
            break;
        case '\t':
            into += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(symbol) < 0x20)
            {
                char escaped[8];
                std::snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(symbol));
                into += escaped;
            }
            else
            {
                into += symbol;
            }
        }
    }
    into += '"';
}

void appendUtf8(uint32_t point, std::string& into)
{
    if (point < 0x80)
    {
        into += static_cast<char>(point);
    }
    else if (point < 0x800)
    {
        into += static_cast<char>(0xC0 | (point >> 6));
        into += static_cast<char>(0x80 | (point & 0x3F));
    }
    else if (point < 0x10000)
    {
        into += static_cast<char>(0xE0 | (point >> 12));
        into += static_cast<char>(0x80 | ((point >> 6) & 0x3F));
        into += static_cast<char>(0x80 | (point & 0x3F));
    }
    else
    {
        into += static_cast<char>(0xF0 | (point >> 18));
        into += static_cast<char>(0x80 | ((point >> 12) & 0x3F));
        into += static_cast<char>(0x80 | ((point >> 6) & 0x3F));
        into += static_cast<char>(0x80 | (point & 0x3F));
    }
}

class Reader
{
public:
    explicit Reader(std::string_view source) : text(source)
    {
    }

    std::optional<Json> document()
    {
        std::optional<Json> value = element(0);
        skipSpace();
        return value && position == text.size() ? value : std::nullopt;
    }

private:
    void skipSpace()
    {
        while (position < text.size()
            && (text[position] == ' ' || text[position] == '\n' || text[position] == '\r' || text[position] == '\t'))
        {
            ++position;
        }
    }

    bool take(char expected)
    {
        skipSpace();
        if (position >= text.size() || text[position] != expected)
        {
            return false;
        }
        ++position;
        return true;
    }

    bool literal(std::string_view word)
    {
        if (text.substr(position, word.size()) != word)
        {
            return false;
        }
        position += word.size();
        return true;
    }

    std::optional<Json> element(int depth)
    {
        skipSpace();
        if (depth > DEPTH_LIMIT || position >= text.size())
        {
            return std::nullopt;
        }
        switch (text[position])
        {
        case '{':
            return object(depth);
        case '[':
            return array(depth);
        case '"':
        {
            const std::optional<std::string> value = string();
            return value ? std::optional<Json>(Json(*value)) : std::nullopt;
        }
        case 't':
            return literal("true") ? std::optional<Json>(Json(true)) : std::nullopt;
        case 'f':
            return literal("false") ? std::optional<Json>(Json(false)) : std::nullopt;
        case 'n':
            return literal("null") ? std::optional<Json>(Json()) : std::nullopt;
        default:
            return number();
        }
    }

    std::optional<Json> number()
    {
        constexpr std::string_view NUMERIC = "+-.0123456789eE";
        const size_t begin = position;
        while (position < text.size() && NUMERIC.find(text[position]) != std::string_view::npos)
        {
            ++position;
        }
        const std::string digits(text.substr(begin, position - begin));
        char* end = nullptr;
        const double value = std::strtod(digits.c_str(), &end);
        if (digits.empty() || end != digits.c_str() + digits.size())
        {
            return std::nullopt;
        }
        return Json(value);
    }

    std::optional<uint32_t> hexQuad()
    {
        if (position + 4 > text.size())
        {
            return std::nullopt;
        }
        uint32_t value = 0;
        const char* begin = text.data() + position;
        const auto [end, failure] = std::from_chars(begin, begin + 4, value, 16);
        if (failure != std::errc() || end != begin + 4)
        {
            return std::nullopt;
        }
        position += 4;
        return value;
    }

    std::optional<std::string> string()
    {
        if (!take('"'))
        {
            return std::nullopt;
        }
        std::string value;
        while (position < text.size())
        {
            const char symbol = text[position++];
            if (symbol == '"')
            {
                return value;
            }
            if (symbol != '\\')
            {
                value += symbol;
                continue;
            }
            if (position >= text.size() || !escape(value))
            {
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    bool escape(std::string& value)
    {
        const char symbol = text[position++];
        switch (symbol)
        {
        case 'n':
            value += '\n';
            return true;
        case 'r':
            value += '\r';
            return true;
        case 't':
            value += '\t';
            return true;
        case 'b':
            value += '\b';
            return true;
        case 'f':
            value += '\f';
            return true;
        case 'u':
        {
            std::optional<uint32_t> point = hexQuad();
            if (!point)
            {
                return false;
            }
            if (*point >= 0xD800 && *point < 0xDC00 && literal("\\u"))
            {
                const std::optional<uint32_t> low = hexQuad();
                if (!low)
                {
                    return false;
                }
                point = 0x10000 + ((*point - 0xD800) << 10) + (*low - 0xDC00);
            }
            appendUtf8(*point, value);
            return true;
        }
        default:
            value += symbol;
            return true;
        }
    }

    std::optional<Json> array(int depth)
    {
        take('[');
        Json result = Json::array();
        if (take(']'))
        {
            return result;
        }
        do
        {
            std::optional<Json> item = element(depth + 1);
            if (!item)
            {
                return std::nullopt;
            }
            result.push(std::move(*item));
        } while (take(','));
        return take(']') ? std::optional<Json>(std::move(result)) : std::nullopt;
    }

    std::optional<Json> object(int depth)
    {
        take('{');
        Json result = Json::object();
        if (take('}'))
        {
            return result;
        }
        do
        {
            skipSpace();
            std::optional<std::string> key = string();
            if (!key || !take(':'))
            {
                return std::nullopt;
            }
            std::optional<Json> value = element(depth + 1);
            if (!value)
            {
                return std::nullopt;
            }
            result.set(std::move(*key), std::move(*value));
        } while (take(','));
        return take('}') ? std::optional<Json>(std::move(result)) : std::nullopt;
    }

    std::string_view text;
    size_t position = 0;
};

}

Json::Json(bool value) : tag(Kind::Boolean), truth(value)
{
}

Json::Json(int value) : tag(Kind::Number), numeric(value)
{
}

Json::Json(int64_t value) : tag(Kind::Number), numeric(static_cast<double>(value))
{
}

Json::Json(uint32_t value) : tag(Kind::Number), numeric(value)
{
}

Json::Json(double value) : tag(Kind::Number), numeric(value)
{
}

Json::Json(std::string value) : tag(Kind::String), text(std::move(value))
{
}

Json::Json(std::string_view value) : tag(Kind::String), text(value)
{
}

Json::Json(const char* value) : tag(Kind::String), text(value)
{
}

Json Json::array()
{
    Json result;
    result.tag = Kind::Array;
    return result;
}

Json Json::object()
{
    Json result;
    result.tag = Kind::Object;
    return result;
}

std::optional<Json> Json::parse(std::string_view source)
{
    return Reader(source).document();
}

Json::Kind Json::kind() const
{
    return tag;
}

bool Json::isNull() const
{
    return tag == Kind::Null;
}

bool Json::boolean() const
{
    return truth;
}

double Json::number() const
{
    return numeric;
}

int64_t Json::integer() const
{
    return static_cast<int64_t>(numeric);
}

const std::string& Json::string() const
{
    return text;
}

const std::vector<Json>& Json::items() const
{
    return elements;
}

const Json& Json::at(std::string_view key) const
{
    static const Json missing;
    for (const auto& [name, value] : members)
    {
        if (name == key)
        {
            return value;
        }
    }
    return missing;
}

bool Json::contains(std::string_view key) const
{
    return !at(key).isNull();
}

Json& Json::set(std::string key, Json value)
{
    for (auto& [name, held] : members)
    {
        if (name == key)
        {
            held = std::move(value);
            return *this;
        }
    }
    members.emplace_back(std::move(key), std::move(value));
    return *this;
}

Json& Json::push(Json value)
{
    elements.push_back(std::move(value));
    return *this;
}

std::string Json::dump() const
{
    std::string result;
    write(result);
    return result;
}

void Json::write(std::string& into) const
{
    switch (tag)
    {
    case Kind::Null:
        into += "null";
        return;
    case Kind::Boolean:
        into += truth ? "true" : "false";
        return;
    case Kind::Number:
    {
        if (std::nearbyint(numeric) == numeric && std::fabs(numeric) < 1e15)
        {
            into += std::to_string(static_cast<int64_t>(numeric));
            return;
        }
        char formatted[32];
        std::snprintf(formatted, sizeof(formatted), "%.17g", numeric);
        into += formatted;
        return;
    }
    case Kind::String:
        writeString(text, into);
        return;
    case Kind::Array:
    {
        into += '[';
        for (size_t index = 0; index < elements.size(); ++index)
        {
            into += index == 0 ? "" : ",";
            elements[index].write(into);
        }
        into += ']';
        return;
    }
    case Kind::Object:
    {
        into += '{';
        for (size_t index = 0; index < members.size(); ++index)
        {
            into += index == 0 ? "" : ",";
            writeString(members[index].first, into);
            into += ':';
            members[index].second.write(into);
        }
        into += '}';
        return;
    }
    }
}

}
