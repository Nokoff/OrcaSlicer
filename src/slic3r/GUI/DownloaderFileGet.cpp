#include "DownloaderFileGet.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <curl/curl.h>
#include <boost/nowide/fstream.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/algorithm/string.hpp>
#include <iostream>

#include "format.hpp"
#include "GUI.hpp"
#include "I18N.hpp"
#include "libslic3r/Utils.hpp"

namespace Slic3r {
namespace GUI {

const size_t DOWNLOAD_MAX_CHUNK_SIZE	= 10 * 1024 * 1024;
const size_t DOWNLOAD_SIZE_LIMIT		= 1024 * 1024 * 1024;

std::string FileGet::escape_url(const std::string& unescaped)
{
	std::string ret_val;
	CURL* curl = curl_easy_init();
	if (curl) {
		int decodelen;
		char* decoded = curl_easy_unescape(curl, unescaped.c_str(), unescaped.size(), &decodelen);
		if (decoded) {
			ret_val = std::string(decoded);
			curl_free(decoded);
		}
		curl_easy_cleanup(curl);
	}
	return ret_val;
}
bool FileGet::is_subdomain(const std::string& url, const std::string& domain)
{
	// domain should be f.e. printables.com (.com including)
	char* host;
	std::string host_string;
	CURLUcode rc;
	CURLU* curl = curl_url();
	if (!curl) {
		BOOST_LOG_TRIVIAL(error) << "Failed to init Curl library in function is_domain.";
		return false;
	}
	rc = curl_url_set(curl, CURLUPART_URL, url.c_str(), 0);
	if (rc != CURLUE_OK) {
		curl_url_cleanup(curl);
		return false;
	}
	rc = curl_url_get(curl, CURLUPART_HOST, &host, 0);
	if (rc != CURLUE_OK || !host) {
		curl_url_cleanup(curl);
		return false;
	}
	host_string = std::string(host);
	curl_free(host);
	// now host should be subdomain.domain or just domain
	if (domain == host_string) {
		curl_url_cleanup(curl);
		return true;
	}
	if(boost::ends_with(host_string, "." + domain)) {
		curl_url_cleanup(curl);
		return true;
	}
	curl_url_cleanup(curl);
	return false;
}

namespace {
unsigned get_current_pid()
{
#ifdef WIN32
	return GetCurrentProcessId();
#else
	return ::getpid();
#endif
}
}

// int = DOWNLOAD ID; string = file path
wxDEFINE_EVENT(EVT_DWNLDR_FILE_COMPLETE, wxCommandEvent);
// int = DOWNLOAD ID; string = error msg
wxDEFINE_EVENT(EVT_DWNLDR_FILE_ERROR, wxCommandEvent);
// int = DOWNLOAD ID; string = progress percent
wxDEFINE_EVENT(EVT_DWNLDR_FILE_PROGRESS, wxCommandEvent);
// int = DOWNLOAD ID; string = name
wxDEFINE_EVENT(EVT_DWNLDR_FILE_NAME_CHANGE, wxCommandEvent);
// int = DOWNLOAD ID; 
wxDEFINE_EVENT(EVT_DWNLDR_FILE_PAUSED, wxCommandEvent);
// int = DOWNLOAD ID; 
wxDEFINE_EVENT(EVT_DWNLDR_FILE_CANCELED, wxCommandEvent);

struct FileGet::priv
{
	const int m_id;
	std::string m_url;
	std::string m_filename;
	std::thread m_io_thread;
	wxEvtHandler* m_evt_handler;
	boost::filesystem::path m_dest_folder;
	boost::filesystem::path m_tmp_path; // path when ongoing download
	boost::filesystem::path m_dest_path; // final path; empty until known, kept while paused
	std::atomic_bool m_cancel { false };
	std::atomic_bool m_pause  { false };
	std::atomic_bool m_stopped { false }; // either canceled or paused - download is not running
	size_t m_written { 0 };
	size_t m_absolute_size { 0 };
	priv(int ID, std::string&& url, const std::string& filename, wxEvtHandler* evt_handler, const boost::filesystem::path& dest_folder);

	void get_perform();
	// Entry point of the download thread: reports anything that is thrown instead of letting it
	// terminate the application.
	void run();

	// First free variant of the name in the destination folder; empty when there is none
	std::string find_free_filename(const std::string& filename) const;
	void queue_error(const wxString& message);
	void remove_temporary();
	void finish();
};

FileGet::priv::priv(int ID, std::string&& url, const std::string& filename, wxEvtHandler* evt_handler, const boost::filesystem::path& dest_folder)
	: m_id(ID)
	, m_url(std::move(url))
	, m_filename(filename)
	, m_evt_handler(evt_handler)
	, m_dest_folder(dest_folder)
{
}
std::string extract_remote_filename(const std::string& str) {
    std::regex r("filename=\"([^\"]*)\"");
    std::smatch match;
    if (std::regex_search(str.begin(), str.end(), match, r)) {
        return match.str(1);
    } else {
        return "";
    }
}

// Status code of the last response in the headers received so far (there are several after a redirect)
int last_http_status(const std::string& headers) {
	size_t pos = headers.rfind("\nHTTP/");
	pos = (pos == std::string::npos) ? 0 : pos + 1;
	if (headers.compare(pos, 5, "HTTP/") != 0)
		return 0;
	pos = headers.find(' ', pos);
	return pos == std::string::npos ? 0 : std::atoi(headers.c_str() + pos);
}

std::string FileGet::priv::find_free_filename(const std::string& filename) const
{
	const std::string extension     = boost::filesystem::path(filename).extension().string();
	const std::string just_filename = filename.substr(0, filename.size() - extension.size());
	std::string       candidate     = filename;
	for (size_t version = 1;
		 boost::filesystem::exists(m_dest_folder / candidate) ||
		 boost::filesystem::exists(m_dest_folder / (candidate + "." + std::to_string(get_current_pid()) + ".download"));
		 ++version) {
		if (version > 999)
			return {};
		candidate = GUI::format("%1%(%2%)%3%", just_filename, std::to_string(version), extension);
	}
	return candidate;
}

void FileGet::priv::queue_error(const wxString& message)
{
	wxCommandEvent* evt = new wxCommandEvent(EVT_DWNLDR_FILE_ERROR);
	evt->SetString(message);
	evt->SetInt(m_id);
	m_evt_handler->QueueEvent(evt);
}

void FileGet::priv::remove_temporary()
{
	boost::system::error_code ec;
	if (!m_tmp_path.empty())
		boost::filesystem::remove(m_tmp_path, ec);
	m_written = 0;
}

void FileGet::priv::finish()
{
	if (m_dest_path.empty())
		m_dest_path = m_dest_folder / m_filename;
	boost::system::error_code ec;
	boost::filesystem::rename(m_tmp_path, m_dest_path, ec);
	if (ec) {
		BOOST_LOG_TRIVIAL(error) << "Download: cannot rename " << m_tmp_path << " to " << m_dest_path << ": " << ec.message();
		remove_temporary();
		queue_error(GUI::format_wxstr(_L("Can't create file at %1%"), m_dest_path.string()));
		return;
	}

	wxCommandEvent* evt = new wxCommandEvent(EVT_DWNLDR_FILE_COMPLETE);
	evt->SetString(m_dest_path.wstring());
	evt->SetInt(m_id);
	m_evt_handler->QueueEvent(evt);
}

void FileGet::priv::run()
{
	try {
		get_perform();
	} catch (const std::exception& e) {
		BOOST_LOG_TRIVIAL(error) << "Download failed: " << e.what();
		remove_temporary();
		queue_error(GUI::from_u8(e.what()));
	}
}

void FileGet::priv::get_perform()
{
	assert(m_evt_handler);
	assert(!m_url.empty());
	assert(boost::filesystem::is_directory(m_dest_folder));

	m_stopped = false;

	if (m_written == 0) {
		m_dest_path.clear();
		if (m_filename.empty())
			m_filename = "download";
		const std::string free_filename = find_free_filename(sanitize_filename(m_filename));
		if (free_filename.empty()) {
			queue_error(GUI::format_wxstr(L"Failed to find suitable filename. Last name: %1%.", (m_dest_folder / m_filename).string()));
			return;
		}
		m_filename = free_filename;
		m_tmp_path = m_dest_folder / (m_filename + "." + std::to_string(get_current_pid()) + ".download");
		// Without an extension the name is only a placeholder, the response headers may have a better one.
		if (boost::filesystem::path(m_filename).has_extension())
			m_dest_path = m_dest_folder / m_filename;
	} else if (m_written == m_absolute_size) {
		// Paused after the last byte arrived
		finish();
		return;
	}

	BOOST_LOG_TRIVIAL(info) << GUI::format("Starting download from %1% to %2%. Temp path is %3%", m_url, m_dest_path, m_tmp_path);

	const auto open_file = [this](bool append) -> FILE* {
#ifdef _WIN32
		return _wfopen(m_tmp_path.wstring().c_str(), append ? L"ab" : L"wb");
#else
		return fopen(m_tmp_path.string().c_str(), append ? "ab" : "wb");
#endif
	};
	std::unique_ptr<FILE, int (*)(FILE*)> file(open_file(m_written > 0), &fclose);
	if (!file) {
		// TRN %1% = file path
		queue_error(GUI::format_wxstr(_L("Can't create file at %1%"), m_tmp_path.string()));
		return;
	}

	const std::string range_string = std::to_string(m_written) + "-";
	size_t written_previously   = m_written;
	size_t written_this_session = 0;
	int    http_status          = 0;
	bool   write_failed         = false;

	// Appends what arrived since the last call
	const auto write_new_data = [&](const std::string& buffer) {
		if (write_failed || buffer.size() <= written_this_session)
			return;
		if (written_previously > 0 && written_this_session == 0 && http_status == 200) {
			// The server does not support resuming and sends the whole file again.
			file.reset();
			file.reset(open_file(false));
			written_previously = 0;
			m_written          = 0;
		}
		const size_t count = buffer.size() - written_this_session;
		if (!file || fwrite(buffer.data() + written_this_session, 1, count, file.get()) != count) {
			write_failed = true;
			return;
		}
		written_this_session += count;
		m_written = written_previously + written_this_session;
	};

	const auto fail_write = [&]() {
		file.reset();
		remove_temporary();
		queue_error(GUI::format_wxstr(_L("Can't write to %1%. The disk may be full."), m_tmp_path.string()));
	};

	Http::get(m_url)
		.size_limit(DOWNLOAD_SIZE_LIMIT) //more?
		.set_range(range_string)
		.on_header_callback([&](std::string header) {
			http_status = last_http_status(header);
			if (m_dest_path.empty()) {
				// The name comes from the server, so it must not contain a path.
				const std::string filename = sanitize_filename(extract_remote_filename(header));
				if (!filename.empty()) {
					const std::string free_filename = find_free_filename(filename);
					if (!free_filename.empty()) {
						m_filename  = free_filename;
						m_dest_path = m_dest_folder / m_filename;
					}
				}
			}
		})
		.on_progress([&](Http::Progress progress, bool& cancel) {
			// to prevent multiple calls into following ifs (m_cancel / m_pause)
			if (m_stopped) {
				cancel = true;
				return;
			}
			if (m_cancel) {
				m_stopped = true;
				file.reset();
				remove_temporary();
				cancel = true;
				wxCommandEvent* evt = new wxCommandEvent(EVT_DWNLDR_FILE_CANCELED);
				evt->SetInt(m_id);
				m_evt_handler->QueueEvent(evt);
				return;
				// TODO: send canceled event?
			}
			if (m_pause) {
				m_stopped = true;
				file.reset();
				cancel = true;
				if (m_written == 0)
					remove_temporary();
				wxCommandEvent* evt = new wxCommandEvent(EVT_DWNLDR_FILE_PAUSED);
				evt->SetInt(m_id);
				m_evt_handler->QueueEvent(evt);
				return;
			}

			// The body of an error page is not part of the file
			if (progress.dlnow == 0 || (http_status != 200 && http_status != 206))
				return;

			if (progress.buffer.size() > written_this_session + DOWNLOAD_MAX_CHUNK_SIZE)
				write_new_data(progress.buffer);
			if (write_failed) {
				m_stopped = true;
				cancel    = true;
				fail_write();
				return;
			}

			const size_t offset = http_status == 200 ? 0 : written_previously;
			if (progress.dltotal > 0)
				m_absolute_size = offset + progress.dltotal;
			wxCommandEvent* evt = new wxCommandEvent(EVT_DWNLDR_FILE_PROGRESS);
			const int percent_total = m_absolute_size == 0 ? 0 : int((offset + progress.dlnow) * 100 / m_absolute_size);
			evt->SetString(std::to_string(std::min(percent_total, 100)));
			evt->SetInt(m_id);
			m_evt_handler->QueueEvent(evt);
		})
		.on_error([&](std::string body, std::string error, unsigned status) {
			file.reset();
			remove_temporary();
			// The body of an error response is usually a whole web page
			queue_error(error.empty() ? wxString::Format("HTTP %u", status) : GUI::from_u8(error));
		})
		.on_complete([&](std::string body, unsigned status) {
			http_status = int(status);
			write_new_data(body);
			// Closing flushes the rest, which can fail as well
			if (write_failed || !file || fclose(file.release()) != 0) {
				fail_write();
				return;
			}

			wxCommandEvent* evt = new wxCommandEvent(EVT_DWNLDR_FILE_PROGRESS);
			evt->SetString(std::to_string(100));
			evt->SetInt(m_id);
			m_evt_handler->QueueEvent(evt);

			finish();
		})
		.perform_sync();
}

FileGet::FileGet(int ID, std::string url, const std::string& filename, wxEvtHandler* evt_handler, const boost::filesystem::path& dest_folder)
	: p(new priv(ID, std::move(url), filename, evt_handler, dest_folder))
{}

FileGet::FileGet(FileGet&& other) : p(std::move(other.p)) {}

FileGet::~FileGet()
{
	if (p && p->m_io_thread.joinable()) {
		p->m_cancel = true;
		p->m_io_thread.join();
	}
}

void FileGet::get()
{
	assert(p);
	if (p->m_io_thread.joinable()) {
			// This will stop transfers being done by the thread, if any.
			// Cancelling takes some time, but should complete soon enough.
			p->m_cancel = true;
			p->m_io_thread.join();
	}
	p->m_cancel = false;
	p->m_pause = false;
	p->m_io_thread = std::thread([this]() {
		p->run();
		});
}

void FileGet::cancel()
{
	if(p && p->m_stopped) {
		if (p->m_io_thread.joinable()) {
			p->m_cancel = true;
			p->m_io_thread.join();
			// A paused download leaves its partial file behind
			p->remove_temporary();
			wxCommandEvent* evt = new wxCommandEvent(EVT_DWNLDR_FILE_CANCELED);
			evt->SetInt(p->m_id);
			p->m_evt_handler->QueueEvent(evt);
		}
	}

	if (p)
		p->m_cancel = true;
	
}

void FileGet::pause()
{
	if (p) {
		p->m_pause = true;
	}
}
void FileGet::resume()
{
	assert(p);
	if (p->m_io_thread.joinable()) {
		// This will stop transfers being done by the thread, if any.
		// Cancelling takes some time, but should complete soon enough.
		p->m_cancel = true;
		p->m_io_thread.join();
	}
	p->m_cancel = false;
	p->m_pause = false;
	p->m_io_thread = std::thread([this]() {
		p->run();
		});
}
}
}
