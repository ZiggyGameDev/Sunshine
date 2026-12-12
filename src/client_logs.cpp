/**
 * @file src/client_logs.cpp
 * @brief The moonlight-fixed client log receiver and status heartbeat. See client_logs.h.
 *
 * Wire format, one TCP connection per client process (reconnects append to the same file):
 *
 *   MLFIX-LOG 1 name=<client name> start=<process start, unix seconds> pid=<pid> version=<v>\n
 *   <log text, as written to the client's own log file>...
 *
 * Only LAN, Tailscale and loopback addresses are accepted (net::from_address() != WAN).
 */
// standard includes
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iomanip>
#include <list>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
  #include <process.h>
  #define FIXED_GETPID _getpid
#else
  #include <unistd.h>
  #define FIXED_GETPID getpid
#endif

// lib includes
#include <boost/asio.hpp>

// local includes
#include "client_logs.h"
#include "globals.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"
#include "rtsp.h"

#ifndef FIXED_BUILD
  #define FIXED_BUILD 0
#endif

using namespace std::literals;
namespace asio = boost::asio;
using tcp = asio::ip::tcp;
namespace fs = std::filesystem;

namespace client_logs {
  namespace {
    constexpr std::size_t MAX_CONNECTIONS = 16;
    constexpr std::uintmax_t MAX_FILE_BYTES = 200ull * 1024 * 1024;
    constexpr auto RETENTION = std::chrono::hours(24 * 30);
    constexpr auto HEARTBEAT_INTERVAL = 5s;

    std::atomic<std::size_t> g_connections {0};

    fs::path logs_root() {
      return platf::appdata() / "client_logs";
    }

    std::string local_time(std::time_t t, const char *fmt) {
      std::tm tm {};
#ifdef _WIN32
      localtime_s(&tm, &t);
#else
      localtime_r(&t, &tm);
#endif
      std::ostringstream ss;
      ss << std::put_time(&tm, fmt);
      return ss.str();
    }

    /// "2026-12-12 18:23:49.199", the host's wall clock in the format both logs use
    std::string host_time_ms() {
      const auto now = std::chrono::system_clock::now();
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
      std::ostringstream ss;
      ss << local_time(std::chrono::system_clock::to_time_t(now), "%Y-%m-%d %H:%M:%S") << '.' << std::setw(3) << std::setfill('0') << ms;
      return ss.str();
    }

    /// Keep [A-Za-z0-9._-], so a client name can't escape client_logs/.
    std::string sanitize(std::string_view in, std::size_t max_len = 64) {
      std::string out;
      for (char c : in) {
        if (out.size() >= max_len) {
          break;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') {
          out += c;
        } else if (c == ' ') {
          out += '_';
        }
      }
      while (!out.empty() && out.front() == '.') {
        out.erase(out.begin());
      }
      return out;
    }

    /// "MLFIX-LOG 1 a=b c=d" -> {a:b, c:d}. Values run to the next " key=" or end of line.
    std::map<std::string, std::string> parse_header(const std::string &line) {
      std::map<std::string, std::string> out;
      std::istringstream ss(line);
      std::string magic, ver, token;
      ss >> magic >> ver;
      if (magic != "MLFIX-LOG" || ver != "1") {
        return out;
      }
      out["_ok"] = "1";
      while (ss >> token) {
        auto eq = token.find('=');
        if (eq != std::string::npos) {
          out[token.substr(0, eq)] = token.substr(eq + 1);
        }
      }
      return out;
    }

    void prune_old_logs() {
      std::error_code ec;
      if (!fs::exists(logs_root(), ec)) {
        return;
      }
      const auto cutoff = fs::file_time_type::clock::now() - RETENTION;
      for (auto it = fs::recursive_directory_iterator(logs_root(), ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec) && it->last_write_time(ec) < cutoff) {
          fs::remove(it->path(), ec);
        }
      }
    }

    /// One file per client process. Several connections from the same process (reconnects)
    /// share it, so writes go through a per-file mutex.
    struct log_file_t {
      std::mutex lock;
      std::ofstream out;
      std::uintmax_t bytes = 0;
      bool capped = false;
    };

    std::mutex g_files_lock;
    std::map<fs::path, std::weak_ptr<log_file_t>> g_files;

    std::shared_ptr<log_file_t> open_log(const fs::path &path) {
      std::scoped_lock lk(g_files_lock);
      if (auto existing = g_files[path].lock()) {
        return existing;
      }
      std::error_code ec;
      fs::create_directories(path.parent_path(), ec);
      auto f = std::make_shared<log_file_t>();
      f->bytes = fs::exists(path, ec) ? fs::file_size(path, ec) : 0;
      f->out.open(path, std::ios::binary | std::ios::app);
      if (!f->out) {
        return nullptr;
      }
      g_files[path] = f;
      return f;
    }

    void write_log(log_file_t &f, std::string_view data) {
      std::scoped_lock lk(f.lock);
      if (f.capped) {
        return;
      }
      if (f.bytes + data.size() > MAX_FILE_BYTES) {
        f.out << "\n#### log size limit reached on the host, dropping the rest\n";
        f.out.flush();
        f.capped = true;
        return;
      }
      f.out.write(data.data(), (std::streamsize) data.size());
      f.out.flush();
      f.bytes += data.size();
    }

    void handle_connection(tcp::socket sock) {
      platf::set_thread_name("client_logs::conn");
      boost::system::error_code ec;
      const auto remote = sock.remote_endpoint(ec);
      const auto ip = ec ? "unknown"s : net::addr_to_normalized_string(remote.address());
      sock.set_option(asio::socket_base::keep_alive(true), ec);

      // Header: one line, at most 1 KiB
      asio::streambuf buf;
      auto n = asio::read_until(sock, buf, '\n', ec);
      if (ec || n > 1024) {
        return;
      }
      std::string header(asio::buffers_begin(buf.data()), asio::buffers_begin(buf.data()) + n - 1);
      buf.consume(n);
      if (!header.empty() && header.back() == '\r') {
        header.pop_back();
      }
      auto fields = parse_header(header);
      if (fields.empty()) {
        BOOST_LOG(warning) << "client_logs: bad header from "sv << ip;
        return;
      }

      auto name = sanitize(fields["name"]);
      if (name.empty()) {
        name = sanitize(ip);
      }
      std::time_t start = 0;
      try {
        start = (std::time_t) std::stoll(fields["start"]);
      } catch (...) {
        start = std::time(nullptr);
      }
      auto pid = sanitize(fields["pid"], 16);
      auto path = logs_root() / name / (local_time(start, "%Y%m%d-%H%M%S") + "-" + (pid.empty() ? "0" : pid) + ".log");

      auto file = open_log(path);
      if (!file) {
        BOOST_LOG(warning) << "client_logs: can't open "sv << path.string();
        return;
      }
      BOOST_LOG(info) << "client_logs: "sv << name << " (" << ip << ", " << fields["version"] << ") -> " << path.filename().string();

      write_log(*file, "#### " + local_time(std::time(nullptr), "%Y-%m-%d %H:%M:%S") + " connected from " + ip + " [" + header + "]\n");
      if (buf.size()) {
        std::string rest(asio::buffers_begin(buf.data()), asio::buffers_end(buf.data()));
        write_log(*file, rest);
      }

      // Every 10 s, after a chunk that ends a line, note the host's clock. Lines arrive within
      // about a second of being written, so incident.py compares the line just before each
      // marker with the marker to work out how far the client's clock is from this one.
      std::array<char, 16384> chunk;
      auto last_marker = std::chrono::steady_clock::now() - 1h;
      for (;;) {
        auto got = sock.read_some(asio::buffer(chunk), ec);
        if (got) {
          write_log(*file, std::string_view(chunk.data(), got));
          const auto now = std::chrono::steady_clock::now();
          if (chunk[got - 1] == '\n' && now - last_marker >= 10s) {
            write_log(*file, "#### host-clock " + host_time_ms() + "\n");
            last_marker = now;
          }
        }
        if (ec) {
          break;
        }
      }
      write_log(*file, "\n#### " + local_time(std::time(nullptr), "%Y-%m-%d %H:%M:%S") + " disconnected (" + ec.message() + ")\n");
    }

    void write_status(std::time_t started) {
      std::ostringstream js;
      js << "{\n"
         << "  \"pid\": " << FIXED_GETPID() << ",\n"
         << "  \"version\": \"" << PROJECT_VERSION << "\",\n"
         << "  \"build\": " << FIXED_BUILD << ",\n"
         << "  \"active_sessions\": " << rtsp_stream::session_count() << ",\n"
         << "  \"started\": " << started << ",\n"
         << "  \"unix_time\": " << std::time(nullptr) << "\n"
         << "}\n";
      auto path = platf::appdata() / "fixed_status.json";
      auto tmp = path;
      tmp += ".tmp";
      {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << js.str();
      }
      std::error_code ec;
      fs::rename(tmp, path, ec);
    }
  }  // namespace

  void start() {
    platf::set_thread_name("client_logs");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);
    const auto started = std::time(nullptr);

    prune_old_logs();

    asio::io_context io;
    tcp::acceptor acceptor(io);
    boost::system::error_code ec;
    acceptor.open(tcp::v4(), ec);
    if (!ec) {
      acceptor.set_option(asio::socket_base::reuse_address(true), ec);
      acceptor.bind(tcp::endpoint(asio::ip::address_v4::any(), DEFAULT_PORT), ec);
    }
    if (!ec) {
      acceptor.listen(asio::socket_base::max_listen_connections, ec);
    }

    // Accepted sockets live on their own io_context, never destroyed, because their
    // connection threads are detached and may outlive this function at shutdown.
    static auto *conn_io = new asio::io_context;

    std::function<void()> do_accept = [&]() {
      acceptor.async_accept(*conn_io, [&](const boost::system::error_code &aec, tcp::socket sock) {
        if (aec == asio::error::operation_aborted || !acceptor.is_open()) {
          return;
        }
        if (!aec) {
          boost::system::error_code rec;
          auto remote = sock.remote_endpoint(rec);
          if (!rec && net::from_address(remote.address().to_string()) != net::WAN && g_connections < MAX_CONNECTIONS) {
            ++g_connections;
            std::thread([s = std::move(sock)]() mutable {
              handle_connection(std::move(s));
              --g_connections;
            }).detach();
          }
        }
        do_accept();
      });
    };

    std::jthread accept_thread;
    if (ec) {
      BOOST_LOG(warning) << "client_logs: can't listen on port "sv << DEFAULT_PORT << ": " << ec.message();
    } else {
      BOOST_LOG(info) << "client_logs: receiving client logs on port "sv << DEFAULT_PORT << " into " << logs_root().string();
      do_accept();
      accept_thread = std::jthread([&io] {
        platf::set_thread_name("client_logs::accept");
        io.run();
      });
    }

    while (!shutdown_event->peek()) {
      write_status(started);
      shutdown_event->view(HEARTBEAT_INTERVAL);
    }

    io.stop();
    if (accept_thread.joinable()) {
      accept_thread.join();
    }
    acceptor.close(ec);
  }
}  // namespace client_logs
