#pragma once

#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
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
    try
    {
        error = picojson::parse(root, body);
    }
    catch (std::exception const& ex)
    {
        // picojson throws for a number that no double holds.
        root = picojson::value();
        error = ex.what();
    }
    return root;
}

// A JSON file of an MXL domain. At most 64 KiB are read: a larger file is cut off, so it is no valid JSON.
inline std::string readSmallFile(std::filesystem::path const& file)
{
    std::string text(64 * 1024, '\0');
    std::ifstream in(file, std::ios::binary);
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(in.gcount()));
    return text;
}

// The whole number in `key`, or nothing: it is missing, no number, has a fraction or is not in min to max.
// Checked before the cast: a double outside of int has no defined result.
inline std::optional<int> fieldInt(picojson::value const& root, char const* key, int min, int max)
{
    if (!root.is<picojson::object>() || !root.get(key).is<double>())
    {
        return std::nullopt;
    }
    double const value = root.get(key).get<double>();
    if (!(value >= min && value <= max) || value != std::floor(value))
    {
        return std::nullopt;
    }
    return static_cast<int>(value);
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
