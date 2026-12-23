#pragma once

#include <string>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>

namespace Slic3r {
namespace LocalRequest {

// Whether "host" or "host:port" names this computer.
inline bool is_loopback_host(std::string host)
{
    boost::algorithm::to_lower(host);
    if (boost::algorithm::starts_with(host, "[")) {
        const size_t end = host.find(']');
        if (end == std::string::npos || (end + 1 < host.size() && host[end + 1] != ':'))
            return false;
        host.resize(end + 1);
    } else if (const size_t colon = host.find(':'); colon != std::string::npos)
        host.resize(colon);
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

// Whether the Origin header belongs to a page this application serves itself.
inline bool is_local_origin(const std::string& origin)
{
    const size_t scheme_end = origin.find("://");
    if (scheme_end == std::string::npos)
        return false; // Includes "null", which any website can send from a sandboxed frame.
    const std::string scheme = origin.substr(0, scheme_end);
    return (scheme == "http" || scheme == "https") && is_loopback_host(origin.substr(scheme_end + 3));
}

// The local HTTP servers hand out files of the user, and every website open in a browser on this computer can reach
// them. Refuse a page of another site, and one whose own domain name was pointed at this computer (DNS rebinding).
inline bool is_allowed(const std::string& host, const std::string& origin)
{
    return (host.empty() || is_loopback_host(host)) && (origin.empty() || is_local_origin(origin));
}

} // namespace LocalRequest
} // namespace Slic3r
