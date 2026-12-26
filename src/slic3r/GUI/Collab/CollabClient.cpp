#include "CollabClient.hpp"

#include <boost/log/trivial.hpp>

namespace Slic3r { namespace GUI { namespace Collab {

namespace beast     = boost::beast;
namespace websocket = beast::websocket;
namespace net       = boost::asio;
using tcp           = net::ip::tcp;

static constexpr std::size_t MAX_MESSAGE_SIZE = 512ull * 1024ull * 1024ull;
static constexpr auto        CONNECT_TIMEOUT  = std::chrono::seconds(15);

void CollabClient::connect(const std::string &host, unsigned short port)
{
    if (m_ioc != nullptr)
        return;

    m_stopping.store(false);
    m_ioc = std::make_unique<net::io_context>();
    m_ws  = std::make_unique<websocket::stream<tcp::socket>>(*m_ioc);

    // Everything below is asynchronous, so that disconnect() can interrupt it at
    // any time by stopping the io context. A blocking connect to a host which does
    // not answer would keep disconnect(), and with it the UI, waiting for minutes.
    m_resolver      = std::make_unique<tcp::resolver>(*m_ioc);
    m_connect_timer = std::make_unique<net::steady_timer>(*m_ioc);

    m_connect_timer->expires_after(CONNECT_TIMEOUT);
    m_connect_timer->async_wait([this](beast::error_code ec) {
        if (ec)
            return; // Cancelled, the connection was established in time.
        // Aborts the pending connect, which then reports the failure.
        m_connect_timed_out = true;
        m_resolver->cancel();
        beast::error_code ignored;
        m_ws->next_layer().close(ignored);
    });

    m_resolver->async_resolve(host, std::to_string(port), [this, host, port](beast::error_code ec, tcp::resolver::results_type results) {
        if (ec || m_connect_timed_out) {
            handle_connect_failure(ec);
            return;
        }
        net::async_connect(m_ws->next_layer(), results, [this, host, port](beast::error_code ec, const tcp::endpoint &) {
            if (ec || m_connect_timed_out) {
                handle_connect_failure(ec);
                return;
            }
            // The websocket stream applies its own timeout from here on.
            m_connect_timer->cancel();

            m_ws->read_message_max(MAX_MESSAGE_SIZE);
            m_ws->set_option(websocket::stream_base::timeout::suggested(beast::role_type::client));
            m_ws->set_option(websocket::stream_base::decorator([](websocket::request_type &req) {
                req.set(beast::http::field::user_agent, "OrcaSlicer-Collab");
            }));
            m_ws->async_handshake(host + ":" + std::to_string(port), "/", [this, host, port](beast::error_code ec) {
                if (ec) {
                    handle_connect_failure(ec);
                    return;
                }
                BOOST_LOG_TRIVIAL(warning) << "CollabClient: websocket handshake OK to " << host << ":" << port;
                m_connected.store(true);
                if (m_on_connect)
                    m_on_connect(true, std::string());
                read_next();
            });
        });
    });

    m_io_thread = std::thread([this]() {
        try {
            m_ioc->run();
        } catch (const std::exception &e) {
            BOOST_LOG_TRIVIAL(error) << "CollabClient io thread exception: " << e.what();
            if (m_connected.load())
                handle_disconnect();
            else if (!m_stopping.load() && m_on_connect)
                m_on_connect(false, e.what());
        }
    });
}

void CollabClient::handle_connect_failure(boost::beast::error_code ec)
{
    m_connect_timer->cancel();
    if (m_connect_timed_out)
        ec = net::error::timed_out;
    BOOST_LOG_TRIVIAL(warning) << "CollabClient: connection failed: " << ec.message();
    if (!m_stopping.load() && m_on_connect)
        m_on_connect(false, ec.message());
}

void CollabClient::disconnect()
{
    if (m_ioc == nullptr)
        return;

    m_stopping.store(true);
    net::post(*m_ioc, [this]() {
        if (m_ws != nullptr) {
            beast::error_code ec;
            m_ws->next_layer().shutdown(tcp::socket::shutdown_both, ec);
            m_ws->next_layer().close(ec);
        }
    });
    m_ioc->stop();
    if (m_io_thread.joinable())
        m_io_thread.join();

    m_connected.store(false);
    m_send_queue.clear();
    m_buffer.consume(m_buffer.size());
    m_connect_timed_out = false;
    m_connect_timer.reset();
    m_resolver.reset();
    m_ws.reset();
    m_ioc.reset();
}

void CollabClient::send(const std::string &message)
{
    if (m_ioc == nullptr || !m_connected.load())
        return;
    net::post(*m_ioc, [this, message]() {
        m_send_queue.push_back(message);
        if (m_send_queue.size() == 1)
            write_next();
    });
}

void CollabClient::read_next()
{
    m_ws->async_read(m_buffer, [this](beast::error_code ec, std::size_t) {
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "CollabClient: read ended: " << ec.message();
            handle_disconnect();
            return;
        }
        std::string message = beast::buffers_to_string(m_buffer.data());
        BOOST_LOG_TRIVIAL(warning) << "CollabClient: received " << message.size() << " bytes";
        m_buffer.consume(m_buffer.size());
        if (m_on_message)
            m_on_message(message);
        read_next();
    });
}

void CollabClient::write_next()
{
    m_ws->text(true);
    m_ws->async_write(net::buffer(m_send_queue.front()), [this](beast::error_code ec, std::size_t bytes) {
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "CollabClient: write failed: " << ec.message();
            handle_disconnect();
            return;
        }
        BOOST_LOG_TRIVIAL(warning) << "CollabClient: sent " << bytes << " bytes";
        m_send_queue.pop_front();
        if (!m_send_queue.empty())
            write_next();
    });
}

void CollabClient::handle_disconnect()
{
    const bool was_connected = m_connected.exchange(false);
    if (was_connected && !m_stopping.load() && m_on_disconnect)
        m_on_disconnect();
}

}}} // namespace Slic3r::GUI::Collab
