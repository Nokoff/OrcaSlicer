#include "catch_main.hpp"

#include <catch2/generators/catch_generators.hpp>

#include "slic3r/GUI/DownloaderFileGet.hpp"

#include <boost/asio.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <wx/app.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r::GUI;
using boost::asio::ip::tcp;
namespace fs = boost::filesystem;

namespace {

// Serves one file on the loopback interface, slowly enough to pause the download in the middle.
class FileServer
{
public:
    struct Options
    {
        std::string header;                // extra response header line, including the line end
        bool        supports_range{true};
        unsigned    status{0};             // answer with this error status instead of the file
        bool        slow{false};
    };

    FileServer(std::string content, Options options)
        : m_content(std::move(content)), m_options(std::move(options)),
          m_acceptor(m_io, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0)), m_port(m_acceptor.local_endpoint().port())
    {
        m_thread = std::thread([this] {
            for (;;) {
                boost::system::error_code ec;
                tcp::socket               socket(m_io);
                m_acceptor.accept(socket, ec);
                if (ec || m_stop)
                    return;
                serve(socket);
            }
        });
    }
    ~FileServer()
    {
        m_stop = true;
        boost::system::error_code ec;
        tcp::socket               wake_up(m_io);
        wake_up.connect(tcp::endpoint(boost::asio::ip::address_v4::loopback(), m_port), ec);
        m_thread.join();
    }
    std::string url(const std::string &name) const { return "http://127.0.0.1:" + std::to_string(m_port) + "/" + name; }

private:
    void serve(tcp::socket &socket)
    {
        boost::system::error_code ec;
        std::string               request;
        boost::asio::read_until(socket, boost::asio::dynamic_buffer(request), "\r\n\r\n", ec);
        size_t     offset = 0;
        const auto range  = request.find("bytes=");
        if (range != std::string::npos && m_options.supports_range)
            offset = std::stoul(request.substr(range + 6));
        const std::string body = m_options.status != 0 ? "<html>error</html>" : m_content.substr(offset);
        std::string answer = "HTTP/1.1 " + std::to_string(m_options.status != 0 ? m_options.status : m_options.supports_range ? 206 : 200) +
                             " X\r\n" + m_options.header + "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        boost::asio::write(socket, boost::asio::buffer(answer), ec);
        const size_t step = 1024 * 1024;
        for (size_t i = 0; i < body.size() && !ec && !m_stop; i += step) {
            boost::asio::write(socket, boost::asio::buffer(body.data() + i, std::min(step, body.size() - i)), ec);
            if (m_options.slow)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    std::string             m_content;
    Options                 m_options;
    boost::asio::io_context m_io;
    tcp::acceptor           m_acceptor;
    unsigned short          m_port;
    std::atomic<bool>       m_stop{false};
    std::thread             m_thread;
};

// wxWidgets drops queued events while there is no application object.
struct ScopedApp
{
    wxAppConsole app;
    wxAppConsole *previous{wxAppConsole::GetInstance()};
    ScopedApp() { wxAppConsole::SetInstance(&app); }
    ~ScopedApp() { wxAppConsole::SetInstance(previous); }
};

struct Listener : public wxEvtHandler
{
    int                      completed{0}, errors{0}, paused{0};
    int                      percent{0};
    std::string              path;

    Listener()
    {
        Bind(EVT_DWNLDR_FILE_COMPLETE, [this](wxCommandEvent &e) { ++completed; path = e.GetString().ToUTF8().data(); });
        Bind(EVT_DWNLDR_FILE_ERROR, [this](wxCommandEvent &) { ++errors; });
        Bind(EVT_DWNLDR_FILE_PAUSED, [this](wxCommandEvent &) { ++paused; });
        Bind(EVT_DWNLDR_FILE_PROGRESS, [this](wxCommandEvent &e) { percent = std::stoi(e.GetString().ToStdString()); });
    }
    template<class Condition> bool wait(Condition condition)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!condition()) {
            if (std::chrono::steady_clock::now() > end)
                return false;
            wxAppConsole::GetInstance()->ProcessPendingEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
};

struct TemporaryFolder
{
    fs::path path = fs::temp_directory_path() / fs::unique_path("orca-download-%%%%-%%%%");
    TemporaryFolder() { fs::create_directories(path / "downloads"); }
    ~TemporaryFolder() { boost::system::error_code ec; fs::remove_all(path, ec); }
    fs::path downloads() const { return path / "downloads"; }
    size_t file_count() const { return size_t(std::distance(fs::directory_iterator(downloads()), fs::directory_iterator())); }
};

std::string test_content(size_t size)
{
    std::string content(size, '\0');
    unsigned    value = 12345;
    for (char &c : content) {
        value = value * 1103515245u + 12345u;
        c     = char(value >> 16);
    }
    return content;
}

std::string read_file(const std::string &path)
{
    boost::nowide::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

} // namespace

TEST_CASE("A paused download resumes and keeps its name and content", "[Downloader]")
{
    const bool        supports_range = GENERATE(true, false);
    const std::string content        = test_content(48 * 1024 * 1024);
    FileServer        server(content, {"", supports_range, 0, true});
    ScopedApp         app;
    TemporaryFolder   folder;
    Listener          listener;
    FileGet           download(1, server.url("model.3mf"), "model.3mf", &listener, folder.downloads());

    download.get();
    // Past the first chunk of 10 MB, so that a part of the file is on the disk
    REQUIRE(listener.wait([&] { return listener.percent >= 40; }));
    download.pause();
    REQUIRE(listener.wait([&] { return listener.paused == 1; }));
    REQUIRE(folder.file_count() == 1);

    download.resume();
    REQUIRE(listener.wait([&] { return listener.completed + listener.errors > 0; }));
    CHECK(listener.errors == 0);
    CHECK(fs::path(listener.path).filename() == "model.3mf");
    CHECK((read_file(listener.path) == content));
    CHECK(folder.file_count() == 1);
}

TEST_CASE("The file name sent by a server cannot leave the download folder", "[Downloader]")
{
    FileServer      server("solid x", {"Content-Disposition: attachment; filename=\"../escaped.stl\"\r\n"});
    ScopedApp       app;
    TemporaryFolder folder;
    Listener        listener;
    FileGet         download(1, server.url("download"), "download", &listener, folder.downloads());

    download.get();
    REQUIRE(listener.wait([&] { return listener.completed + listener.errors > 0; }));
    CHECK(listener.completed == 1);
    CHECK(fs::path(listener.path).parent_path() == folder.downloads());
    CHECK(fs::path(listener.path).extension() == ".stl");
    CHECK_FALSE(fs::exists(folder.path / "escaped.stl"));
}

TEST_CASE("A download without any extension still completes", "[Downloader]")
{
    FileServer      server("solid x", {});
    ScopedApp       app;
    TemporaryFolder folder;
    Listener        listener;
    FileGet         download(1, server.url("download"), "download", &listener, folder.downloads());

    download.get();
    REQUIRE(listener.wait([&] { return listener.completed + listener.errors > 0; }));
    CHECK(listener.completed == 1);
    CHECK(read_file(listener.path) == "solid x");
}

TEST_CASE("A failed download leaves nothing behind", "[Downloader]")
{
    FileServer      server("solid x", {"", true, 404});
    ScopedApp       app;
    TemporaryFolder folder;
    Listener        listener;
    FileGet         download(1, server.url("model.3mf"), "model.3mf", &listener, folder.downloads());

    download.get();
    REQUIRE(listener.wait([&] { return listener.completed + listener.errors > 0; }));
    CHECK(listener.errors == 1);
    CHECK(folder.file_count() == 0);
}
