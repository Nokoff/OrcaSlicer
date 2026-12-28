#include "catch_main.hpp"

#include "slic3r/Utils/Http.hpp"

#include <boost/asio.hpp>

#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

using namespace Slic3r;
using boost::asio::ip::tcp;

namespace
{

// Answers a single request on the loopback interface with status 200 and an HTML page,
// like the login page of a public Wi-Fi does.
class LoginPageServer
{
public:
    LoginPageServer() : _acceptor(_io, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    {
        _thread = std::thread([this] {
            boost::system::error_code error;
            tcp::socket socket(_io);
            _acceptor.accept(socket, error);
            if (error)
                return;
            std::string request;
            boost::asio::read_until(socket, boost::asio::dynamic_buffer(request), "\r\n\r\n", error);
            const std::string answer = "HTTP/1.1 200 OK\r\nContent-Length: 13\r\nConnection: close\r\n\r\n<html></html>";
            boost::asio::write(socket, boost::asio::buffer(answer), error);
        });
    }
    ~LoginPageServer() { _thread.join(); }

    std::string Url() const { return "http://127.0.0.1:" + std::to_string(_acceptor.local_endpoint().port()) + "/"; }

private:
    boost::asio::io_context _io;
    tcp::acceptor _acceptor;
    std::thread _thread;
};

} // namespace

TEST_CASE("An exception in a completion callback is reported as an error", "[Http]")
{
    LoginPageServer server;
    auto reported = std::make_shared<std::promise<std::string>>();
    auto result = reported->get_future();

    Http::get(server.Url())
        .timeout_max(10)
        .on_complete([](std::string, unsigned) { throw std::runtime_error("not JSON"); })
        .on_error([reported](std::string, std::string error, unsigned) { reported->set_value(error); })
        .perform();

    REQUIRE(result.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    CHECK(result.get().find("not JSON") != std::string::npos);
}

TEST_CASE("An exception in an error callback does not end the application", "[Http]")
{
    auto called = std::make_shared<std::promise<void>>();
    auto result = called->get_future();

    // Nothing listens on port 1
    Http::get("http://127.0.0.1:1/")
        .timeout_max(10)
        .on_error([called](std::string, std::string, unsigned) {
            called->set_value();
            throw std::runtime_error("failed again");
        })
        .perform();

    REQUIRE(result.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
}
