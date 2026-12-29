#include "ForkRelease.hpp"

#include <regex>
#include <sstream>
#include <tuple>

#include "nlohmann/json.hpp"

namespace Slic3r {
namespace ForkRelease {

static const std::string RELEASE_PAGE = "https://github.com/Nokoff/OrcaSlicer/releases/tag/";

// The update dialog shows plain text, so drop the Markdown marks used in our release notes.
static std::string plain_text(const std::string &markdown)
{
    static const std::regex heading("^#+[ \\t]+");
    std::istringstream      in(markdown);
    std::string             out, line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        line = std::regex_replace(line, heading, "");
        for (const std::string mark : {"**", "`"})
            for (size_t pos = line.find(mark); pos != std::string::npos; pos = line.find(mark, pos))
                line.erase(pos, mark.size());
        out += line + '\n';
    }
    while (!out.empty() && out.back() == '\n')
        out.pop_back();
    return out;
}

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
        release.notes = plain_text(notes->get<std::string>());
    return release;
}

} // namespace ForkRelease
} // namespace Slic3r
