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
// has the flow `flowId` on disk wins, then `livePath` (the directory whose copy the reader found alive),
// then an original before a mirror.
std::optional<DomainInfo> resolveDomain(std::string const& root, std::string const& id, std::string const& flowId = {}, std::string const& livePath = {});
bool isMirrorDomain(std::string const& domainDir);
std::string lowerId(std::string id);
std::optional<std::string> readDomainId(std::string const& domainDir);
// Removes what MXL makes in a domain (flows, .mxl-tmp-* of a creation that was cut off, domain_def.json,
// options.json), and the directory when nothing else is in it. Links go, not what they point at.
// False: the directory is still there.
bool removeDomain(std::string const& domainDir);
} // namespace scopes
