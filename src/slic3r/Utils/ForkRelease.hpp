#pragma once

#include <optional>
#include <string>

namespace Slic3r {

// Reads the releases of this fork from the GitHub API. Kept free of the GUI and the network so it can be tested.
namespace ForkRelease {

// "2.4.2-nokoff.11": the Snapmaker version first, then our own release number. A version without a fork release
// number, like the old v2.4.1 tag, counts as release 0.
struct Version
{
    int major{0}, minor{0}, patch{0}, release{0};
};

struct Release
{
    std::string version; // without the leading "v"
    std::string url;     // release page, where the user picks the standard or AVX-512 build
    std::string notes;   // Markdown, rendered by the update dialog
};

// Strict: anything but major.minor.patch with an optional "v" prefix and "-nokoff.N" suffix is rejected.
std::optional<Version> parse_version(const std::string &text);

// True when `candidate` is a newer release than `current`; false when either cannot be read.
bool is_newer(const std::string &candidate, const std::string &current);

// Reads the answer of GitHub's /releases/latest. Empty when it is anything else, such as the login page of a public
// Wi-Fi. The link is built from the checked tag and never taken from the answer.
std::optional<Release> parse_latest(const std::string &body);

} // namespace ForkRelease
} // namespace Slic3r
