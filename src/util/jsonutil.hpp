#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <picojson/picojson.h>

namespace scopes::json
{
// More open brackets than this are refused: picojson parses by recursion and has no limit of its own.
constexpr int kMaxDepth = 64;

inline bool tooDeep(std::string_view text)
{
    int depth = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        char const c = text[i];
        if (quoted)
        {
            if (c == '\\')
            {
                ++i;
            }
            else if (c == '"')
            {
                quoted = false;
            }
        }
        else if (c == '"')
        {
            quoted = true;
        }
        else if (c == '[' || c == '{')
        {
            if (++depth > kMaxDepth)
            {
                return true;
            }
        }
        else if (c == ']' || c == '}')
        {
            --depth;
        }
    }
    return false;
}

inline picojson::value parse(std::string_view text, std::string& error)
{
    picojson::value root;
    if (tooDeep(text))
    {
        error = "JSON is nested too deeply";
        return root;
    }
    std::string const body(text);
    error = picojson::parse(root, body);
    return root;
}

inline std::optional<std::string> fieldString(picojson::value const& root, char const* key)
{
    if (!root.is<picojson::object>())
    {
        return std::nullopt;
    }
    auto const& obj = root.get<picojson::object>();
    auto const it = obj.find(key);
    if (it == obj.end() || !it->second.is<std::string>())
    {
        return std::nullopt;
    }
    return it->second.get<std::string>();
}

inline std::string stringify(picojson::value const& value)
{
    return value.serialize();
}
} // namespace scopes::json
