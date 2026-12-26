#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>
#include <string>

#include "slic3r/GUI/Collab/CollabClient.hpp"
#include "slic3r/GUI/Collab/CollabServer.hpp"

using namespace Slic3r::GUI::Collab;

namespace {

constexpr unsigned short   PORT       = 23641;
constexpr unsigned short   PORT_RANGE = 50;
constexpr std::chrono::seconds PATIENCE{10};

// Connects, sends a message and returns the answer of the host.
std::string message_round_trip(CollabClient &client, unsigned short port)
{
    std::promise<bool>        connected;
    std::promise<std::string> received;
    client.set_connect_callback([&](bool success, const std::string &) { connected.set_value(success); });
    client.set_message_callback([&](const std::string &message) { received.set_value(message); });
    client.connect("127.0.0.1", port);

    auto connected_future = connected.get_future();
    auto received_future  = received.get_future();
    std::string message         = "not connected";
    if (connected_future.wait_for(PATIENCE) == std::future_status::ready && connected_future.get()) {
        client.send("paint");
        message = received_future.wait_for(PATIENCE) == std::future_status::ready ? received_future.get() : "no answer";
    }
    client.disconnect();
    return message;
}

} // namespace

TEST_CASE("Collab guests connect, exchange messages and connect again", "[Collab]")
{
    CollabServer server;
    server.set_message_callback([&server](int client_id, const std::string &message) { server.send_to(client_id, message + "!"); });
    const unsigned short port = server.start(PORT, PORT_RANGE);
    REQUIRE(port != 0);

    CollabClient client;
    CHECK(message_round_trip(client, port) == "paint!");
    CHECK(message_round_trip(client, port) == "paint!");
}

TEST_CASE("Leaving a collab session does not wait for a host which never answers", "[Collab][Regression]")
{
    // Accepts the connection on the TCP level but never answers the websocket handshake.
    boost::asio::io_context        io_context;
    boost::asio::ip::tcp::acceptor silent_host(io_context, {boost::asio::ip::address_v4::loopback(), 0});

    CollabClient client;
    client.connect("127.0.0.1", silent_host.local_endpoint().port());
    boost::asio::ip::tcp::socket guest(io_context);
    silent_host.accept(guest);

    const auto start = std::chrono::steady_clock::now();
    client.disconnect();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    CHECK_FALSE(client.is_connected());
}

TEST_CASE("A refused collab connection is reported", "[Collab]")
{
    unsigned short closed_port;
    {
        boost::asio::io_context        io_context;
        boost::asio::ip::tcp::acceptor acceptor(io_context, {boost::asio::ip::address_v4::loopback(), 0});
        closed_port = acceptor.local_endpoint().port();
    }
    std::promise<bool> connected;
    CollabClient       client;
    client.set_connect_callback([&connected](bool success, const std::string &) { connected.set_value(success); });
    client.connect("127.0.0.1", closed_port);

    auto connected_future = connected.get_future();
    REQUIRE(connected_future.wait_for(PATIENCE) == std::future_status::ready);
    CHECK_FALSE(connected_future.get());
}
