#include "domain/scan.hpp"

#include "util/jsonutil.hpp"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace scopes
{
namespace
{
std::optional<picojson::value> readJson(std::filesystem::path const& file)
{
    std::string error;
    auto const root = json::parse(json::readSmallFile(file), error);
    if (!error.empty())
    {
        return std::nullopt;
    }
    return root;
}

bool mirrorFlag(picojson::value const& root)
{
    if (!root.is<picojson::object>())
    {
        return false;
    }
    auto const& obj = root.get<picojson::object>();
    auto const it = obj.find("x-mxl-fabrics-agent");
    if (it == obj.end() || !it->second.is<picojson::object>())
    {
        return false;
    }
    auto const& marker = it->second.get<picojson::object>();
    auto const flag = marker.find("mirror");
    return flag != marker.end() && flag->second.is<bool>() && flag->second.get<bool>();
}
} // namespace

std::string lowerId(std::string id)
{
    std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return id;
}

std::optional<std::string> readDomainId(std::string const& domainDir)
{
    auto const root = readJson(std::filesystem::path(domainDir) / "domain_def.json");
    if (!root)
    {
        return std::nullopt;
    }
    auto const id = json::fieldString(*root, "id");
    return id ? std::optional(lowerId(*id)) : std::nullopt;
}

bool isMirrorDomain(std::string const& domainDir)
{
    auto const root = readJson(std::filesystem::path(domainDir) / "domain_def.json");
    return root && mirrorFlag(*root);
}

std::vector<DomainInfo> scanDomains(std::string const& root)
{
    std::vector<DomainInfo> out;
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec))
    {
        return out;
    }
    for (auto const& entry : std::filesystem::directory_iterator(root, ec))
    {
        if (ec || !entry.is_directory())
        {
            continue;
        }
        auto const def = readJson(entry.path() / "domain_def.json");
        if (!def)
        {
            continue;
        }
        auto const id = json::fieldString(*def, "id");
        if (!id || id->empty())
        {
            continue;
        }
        DomainInfo info;
        info.path = entry.path().string();
        info.id = lowerId(*id);
        info.label = json::fieldString(*def, "label").value_or("");
        info.mirror = mirrorFlag(*def);
        out.push_back(std::move(info));
    }
    return out;
}

std::optional<DomainInfo> resolveDomain(std::string const& root, std::string const& id, std::string const& flowId, std::string const& livePath)
{
    std::optional<DomainInfo> best;
    int bestRank = -1;
    auto const wanted = lowerId(id);
    for (auto const& domain : scanDomains(root))
    {
        if (domain.id != wanted)
        {
            continue;
        }
        std::error_code ec;
        bool const hasFlow = !flowId.empty() && std::filesystem::exists(std::filesystem::path(domain.path) / (flowId + ".mxl-flow"), ec);
        int const rank = (hasFlow ? 4 : 0) + (domain.path == livePath ? 2 : 0) + (domain.mirror ? 0 : 1);
        if (rank > bestRank)
        {
            best = domain;
            bestRank = rank;
        }
    }
    return best;
}

bool removeDomain(std::string const& domainDir)
{
    std::vector<std::filesystem::path> own;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(domainDir, ec), end; !ec && it != end; it.increment(ec))
    {
        auto const name = it->path().filename().string();
        if (it->path().extension() == ".mxl-flow" || name.rfind(".mxl-tmp-", 0) == 0 || name == "domain_def.json" || name == "options.json")
        {
            own.push_back(it->path());
        }
    }
    for (auto const& path : own)
    {
        std::filesystem::remove_all(path, ec);
    }
    return ::rmdir(domainDir.c_str()) == 0; // only when it is empty
}
} // namespace scopes
