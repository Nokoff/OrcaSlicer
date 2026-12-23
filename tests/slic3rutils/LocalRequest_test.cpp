#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/HttpServer.hpp"
#include "slic3r/Utils/LocalRequest.hpp"

using namespace Slic3r;

TEST_CASE("The local server answers this application's own pages", "[LocalRequest]")
{
    CHECK(LocalRequest::is_allowed("127.0.0.1:13629", ""));
    CHECK(LocalRequest::is_allowed("localhost:13629", "http://localhost:13629"));
    CHECK(LocalRequest::is_allowed("127.0.0.1:13629", "http://127.0.0.1:20123"));
    CHECK(LocalRequest::is_allowed("[::1]:13629", "http://[::1]:13629"));
    CHECK(LocalRequest::is_allowed("", ""));
}

TEST_CASE("The local server refuses other websites", "[LocalRequest][Regression]")
{
    CHECK_FALSE(LocalRequest::is_allowed("127.0.0.1:13629", "https://example.com"));
    CHECK_FALSE(LocalRequest::is_allowed("127.0.0.1:13629", "null"));
    CHECK_FALSE(LocalRequest::is_allowed("127.0.0.1:13629", "http://127.0.0.1.example.com"));
    CHECK_FALSE(LocalRequest::is_allowed("127.0.0.1:13629", "http://localhost@example.com"));
    // A domain name that was pointed at this computer.
    CHECK_FALSE(LocalRequest::is_allowed("example.com:13629", ""));
    CHECK_FALSE(LocalRequest::is_allowed("[::1]example.com", ""));
}

TEST_CASE("URL parameters are matched by their whole name", "[HttpServer][Regression]")
{
    const std::string url = "/callback?error_code=7&refresh_expires_in=20&expires_in=10&code=abc";
    CHECK(GUI::url_get_param(url, "code") == "abc");
    CHECK(GUI::url_get_param(url, "error_code") == "7");
    CHECK(GUI::url_get_param(url, "expires_in") == "10");
    CHECK(GUI::url_get_param(url, "refresh_expires_in") == "20");
    CHECK(GUI::url_get_param(url, "state").empty());
}
