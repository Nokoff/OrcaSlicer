#include "ForkRelease.hpp"

#include <regex>
#include <tuple>

#include "nlohmann/json.hpp"

namespace Slic3r {
namespace ForkRelease {

static const std::string RELEASE_PAGE = "https://github.com/Nokoff/OrcaSlicer/releases/tag/";

std::optional<Version> parse_version(const std::string &text)
{
    // At most 6 digits each, so std::stoi cannot overflow.
    static const std::regex pattern("v?([0-9]{1,6})\\.([0-9]{1,6})\\.([0-9]{1,6})(?:-nokoff\\.([0-9]{1,6}))?");
    std::smatch             match;
    if (!std::regex_match(text, match, pattern))
        return std::nullopt;
    Version version;
    version.major   = std::stoi(match[1]);
    version.minor   = std::stoi(match[2]);
    version.patch   = std::stoi(match[3]);
    version.release = match[4].matched ? std::stoi(match[4]) : 0;
    return version;
}

bool is_newer(const std::string &candidate, const std::string &current)
{
    const auto a = parse_version(candidate);
    const auto b = parse_version(current);
    return a && b && std::tie(a->major, a->minor, a->patch, a->release) > std::tie(b->major, b->minor, b->patch, b->release);
}

std::optional<Release> parse_latest(const std::string &body)
{
    const nlohmann::json answer = nlohmann::json::parse(body, nullptr, false);
    if (!answer.is_object())
        return std::nullopt;

    const auto tag = answer.find("tag_name");
    if (tag == answer.end() || !tag->is_string())
        return std::nullopt;
    const std::string tag_name = tag->get<std::string>();
    if (!parse_version(tag_name))
        return std::nullopt;

    Release release;
    release.version  = tag_name.front() == 'v' ? tag_name.substr(1) : tag_name;
    release.url      = RELEASE_PAGE + tag_name;
    const auto notes = answer.find("body");
    if (notes != answer.end() && notes->is_string())
        release.notes = notes->get<std::string>();
    return release;
}

} // namespace ForkRelease
} // namespace Slic3r
