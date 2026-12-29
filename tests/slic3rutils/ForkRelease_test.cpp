#include <catch2/catch_test_macros.hpp>

#include <string>

#include "slic3r/Utils/ForkRelease.hpp"

using namespace Slic3r;

TEST_CASE("Fork releases are ordered by number", "[ForkRelease]")
{
    CHECK(ForkRelease::is_newer("2.4.2-nokoff.10", "2.4.2-nokoff.9"));
    CHECK_FALSE(ForkRelease::is_newer("2.4.2-nokoff.9", "2.4.2-nokoff.10"));
    CHECK_FALSE(ForkRelease::is_newer("2.4.2-nokoff.11", "2.4.2-nokoff.11"));
    CHECK(ForkRelease::is_newer("v2.4.3-nokoff.1", "2.4.2-nokoff.11"));
    CHECK(ForkRelease::is_newer("2.10.0-nokoff.1", "2.9.9-nokoff.3"));
    CHECK_FALSE(ForkRelease::is_newer("v2.4.1", "2.4.1-nokoff.1"));
}

TEST_CASE("Unreadable versions are never newer", "[ForkRelease]")
{
    for (const std::string text : {"", "nightly", "2.4", "2.4.2-beta", "2.4.2-nokoff.", "2.4.2-nokoff.1/../x", "99999999999.0.0"}) {
        INFO(text);
        CHECK_FALSE(ForkRelease::parse_version(text));
        CHECK_FALSE(ForkRelease::is_newer(text, "2.4.2-nokoff.1"));
    }
}

TEST_CASE("The latest release is read from GitHub's answer", "[ForkRelease]")
{
    const auto release = ForkRelease::parse_latest(
        R"({"tag_name":"v2.4.2-nokoff.12","html_url":"https://example.com/","body":"## New\r\n\r\n- **Fast:** run `app.exe`\n"})");
    REQUIRE(release);
    CHECK(release->version == "2.4.2-nokoff.12");
    CHECK(release->url == "https://github.com/Nokoff/OrcaSlicer/releases/tag/v2.4.2-nokoff.12");
    CHECK(release->notes == "## New\r\n\r\n- **Fast:** run `app.exe`\n");

    const auto without_notes = ForkRelease::parse_latest(R"({"tag_name":"v2.4.2-nokoff.12","body":null})");
    REQUIRE(without_notes);
    CHECK(without_notes->notes.empty());
}

TEST_CASE("Answers that are not a release are rejected", "[ForkRelease]")
{
    for (const std::string body : {"", "<html>Sign in</html>", "[]", "{}", R"({"message":"Not Found"})", R"({"tag_name":5})",
                                   R"({"tag_name":"nightly-builds"})"}) {
        INFO(body);
        CHECK_FALSE(ForkRelease::parse_latest(body));
    }
}
