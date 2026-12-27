#pragma once

#include <optional>
#include <string>
#include <vector>

namespace scopes
{
struct DomainInfo
{
    std::string path;
    std::string id;
    std::string label;
    bool mirror = false;
};

// Direct children of root that contain domain_def.json. Identity is the id field.
// Mirror domains (x-mxl-fabrics-agent.mirror == true) are included. Unknown JSON fields are ignored.
std::vector<DomainInfo> scanDomains(std::string const& root);
// The domain with this id. A mirror can carry the id of its origin, so there may be several: the one that
// has the flow `flowId` on disk wins, then an original before a mirror. The files of a flow stay when its
// writer is killed: `deadPath` is the directory whose copy gave no grains, another one with the flow goes first.
std::optional<DomainInfo> resolveDomain(std::string const& root, std::string const& id, std::string const& flowId = {}, std::string const& deadPath = {});
bool isMirrorDomain(std::string const& domainDir);
std::optional<std::string> readDomainId(std::string const& domainDir);
} // namespace scopes
