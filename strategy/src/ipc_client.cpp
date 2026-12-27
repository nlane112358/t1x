#include "strategy/client.hpp"

#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace strategy {

namespace {

using Clock = std::chrono::steady_clock;

int send_flags() noexcept {
#ifdef MSG_NOSIGNAL
    return MSG_NOSIGNAL;
#else
    return 0;
#endif
}

std::string errno_message(std::string_view prefix, int err) {
    return std::string(prefix) + ": " + std::strerror(err);
}

void close_fd(int& fd) noexcept {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

bool set_fd_flags(int fd) noexcept {
    const int cloexec = ::fcntl(fd, F_GETFD);
    if (cloexec < 0 || ::fcntl(fd, F_SETFD, cloexec | FD_CLOEXEC) < 0) {
        return false;
    }
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return false;
    }
#ifdef SO_NOSIGPIPE
    const int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return true;
}

Result<int> connect_unix_socket(
    const std::filesystem::path& socket_path,
    std::chrono::milliseconds timeout) {
    const std::string path_str = socket_path.string();
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path_str.empty() || path_str.size() >= sizeof(addr.sun_path)) {
        return std::unexpected("invalid IPC socket path length: " + path_str);
    }
    std::memcpy(addr.sun_path, path_str.c_str(), path_str.size() + 1);

    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return std::unexpected(errno_message("failed to create AF_UNIX socket", errno));
    }
    if (!set_fd_flags(fd)) {
        const int err = errno;
        close_fd(fd);
        return std::unexpected(errno_message("failed to configure AF_UNIX socket", err));
    }

    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc == 0) {
        return fd;
    }
    if (errno != EINPROGRESS) {
        const int err = errno;
        close_fd(fd);
        return std::unexpected(errno_message("failed to connect to " + path_str, err));
    }

    const auto deadline = Clock::now() + timeout;
    for (;;) {
        const auto now = Clock::now();
        if (now >= deadline) {
            close_fd(fd);
            return std::unexpected("timed out connecting to IPC socket " + path_str);
        }
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int prc = ::poll(&pfd, 1, static_cast<int>(std::max<long long>(1, remaining_ms)));
        if (prc < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            close_fd(fd);
            return std::unexpected(errno_message("poll failed during connect", err));
        }
        if (prc == 0) continue;

        int sock_err = 0;
        socklen_t len = sizeof(sock_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &sock_err, &len) < 0) {
            const int err = errno;
            close_fd(fd);
            return std::unexpected(errno_message("getsockopt(SO_ERROR) failed", err));
        }
        if (sock_err != 0) {
            close_fd(fd);
            return std::unexpected(errno_message("failed to connect to " + path_str, sock_err));
        }
        return fd;
    }
}

bool is_peer_closed_idle_socket(int fd) noexcept {
    if (fd < 0) return true;
    char byte = 0;
    const ssize_t n = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) return true;
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        return true;
    }
    return false;
}

Result<void> write_all_timed(
    int fd,
    std::string_view payload,
    Clock::time_point deadline) {
    std::size_t offset = 0;
    while (offset < payload.size()) {
        const ssize_t written = ::send(
            fd,
            payload.data() + offset,
            payload.size() - offset,
            send_flags());
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const auto now = Clock::now();
            if (now >= deadline) {
                return std::unexpected("timed out writing IPC request");
            }
            const auto remaining_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            const int prc = ::poll(&pfd, 1, static_cast<int>(std::max<long long>(1, remaining_ms)));
            if (prc < 0) {
                if (errno == EINTR) continue;
                return std::unexpected(errno_message("IPC write poll failed", errno));
            }
            if (prc == 0) {
                return std::unexpected("timed out writing IPC request");
            }
            continue;
        }
        return std::unexpected(errno_message("IPC socket write failed", errno));
    }
    return {};
}

// Reads one '\n'-delimited line. Returns std::nullopt ONLY when `allow_timeout` is true
// and the deadline expires before a full line arrives.
Result<std::optional<std::string>> read_line_timed(
    int fd,
    int wake_fd,
    std::string& buffer,
    std::size_t max_line_bytes,
    Clock::time_point deadline,
    bool allow_timeout) {
    for (;;) {
        if (const auto nl = buffer.find('\n'); nl != std::string::npos) {
            std::string line = buffer.substr(0, nl);
            buffer.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return std::optional<std::string>(std::move(line));
        }

        if (buffer.size() > max_line_bytes) {
            buffer.clear();
            return std::unexpected("IPC response exceeded maximum line length");
        }

        char chunk[8192];
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n > 0) {
            buffer.append(chunk, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) {
            return std::unexpected("IPC socket closed by broker");
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return std::unexpected(errno_message("IPC socket read failed", errno));
        }

        const auto now = Clock::now();
        if (now >= deadline) {
            if (allow_timeout) return std::optional<std::string>(std::nullopt);
            return std::unexpected("timed out waiting for IPC response");
        }
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();

        pollfd pfds[2]{};
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        nfds_t nfds = 1;
        if (wake_fd >= 0) {
            pfds[1].fd = wake_fd;
            pfds[1].events = POLLIN;
            nfds = 2;
        }

        const int prc = ::poll(
            pfds,
            nfds,
            static_cast<int>(std::min<long long>(remaining_ms, 60000)));
        if (prc < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(errno_message("IPC read poll failed", errno));
        }
        if (prc == 0) {
            if (Clock::now() >= deadline) {
                if (allow_timeout) return std::optional<std::string>(std::nullopt);
                return std::unexpected("timed out waiting for IPC response");
            }
            continue;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            return std::unexpected("event stream closed");
        }
    }
}

Result<nlohmann::json> unwrap_rpc_envelope(std::string_view raw_line) {
    nlohmann::json response;
    try {
        response = nlohmann::json::parse(raw_line);
    } catch (const std::exception& error) {
        return std::unexpected(std::string("invalid JSON from broker: ") + error.what());
    }
    if (!response.is_object()) {
        return std::unexpected("broker response must be a JSON object");
    }
    if (!response.value("ok", false)) {
        return std::unexpected(response.value("error", std::string("unknown broker error")));
    }
    const auto it = response.find("data");
    if (it == response.end()) {
        return nlohmann::json::object();
    }
    return *it;
}

class IpcEventStream final : public EventStream {
public:
    IpcEventStream(int socket_fd, std::string initial_buffer, std::size_t max_line_bytes)
        : fd_(socket_fd),
          buffer_(std::move(initial_buffer)),
          max_line_bytes_(max_line_bytes) {
        if (::pipe(wake_pipe_) == 0) {
            (void)set_fd_flags(wake_pipe_[0]);
            (void)set_fd_flags(wake_pipe_[1]);
        }
    }

    ~IpcEventStream() override {
        close();
        std::lock_guard lock(read_mutex_);
        close_fd(fd_);
        close_fd(wake_pipe_[0]);
        close_fd(wake_pipe_[1]);
    }

    Result<std::optional<BrokerEvent>> next_event(std::chrono::milliseconds timeout) override {
        if (closed_.load(std::memory_order_acquire)) {
            return std::unexpected("event stream closed");
        }

        std::lock_guard lock(read_mutex_);
        if (closed_.load(std::memory_order_acquire) || fd_ < 0) {
            return std::unexpected("event stream closed");
        }

        const auto deadline = Clock::now() + std::max(timeout, std::chrono::milliseconds{0});
        for (;;) {
            auto line_res = read_line_timed(
                fd_,
                wake_pipe_[0],
                buffer_,
                max_line_bytes_,
                deadline,
                /*allow_timeout=*/true);
            if (!line_res) {
                return std::unexpected(line_res.error());
            }
            if (!line_res->has_value()) {
                return std::optional<BrokerEvent>(std::nullopt);
            }
            if ((*line_res)->empty()) {
                continue;
            }
            auto parsed = parse_broker_event(**line_res);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            return std::optional<BrokerEvent>(std::move(*parsed));
        }
    }

    void close() override {
        const bool was_closed = closed_.exchange(true, std::memory_order_acq_rel);
        if (was_closed) return;

        // Best-effort unsubscribe frame before waking any blocked reader.
        if (fd_ >= 0) {
            constexpr std::string_view unsub = "{\"cmd\":\"unsubscribe\"}\n";
            (void)::send(fd_, unsub.data(), unsub.size(), send_flags());
            (void)::shutdown(fd_, SHUT_RDWR);
        }
        if (wake_pipe_[1] >= 0) {
            const char byte = 1;
            (void)::write(wake_pipe_[1], &byte, 1);
        }
    }

private:
    std::mutex read_mutex_{};
    int fd_ = -1;
    int wake_pipe_[2]{-1, -1};
    std::string buffer_{};
    std::size_t max_line_bytes_ = 1024 * 1024;
    std::atomic<bool> closed_{false};
};

} // namespace

Result<IpcClientConfig> IpcClientConfig::from_env() {
    IpcClientConfig cfg;
    if (const char* sock = std::getenv("IBKRD_SOCKET"); sock != nullptr && *sock != '\0') {
        cfg.socket_path = sock;
    }
    if (const char* timeout_raw = std::getenv("IBKRD_RPC_TIMEOUT_MS");
        timeout_raw != nullptr && *timeout_raw != '\0') {
        long long ms = 0;
        const std::string_view view(timeout_raw);
        const auto [ptr, ec] = std::from_chars(view.data(), view.data() + view.size(), ms);
        if (ec != std::errc{} || ptr != view.data() + view.size() || ms <= 0) {
            return std::unexpected("invalid IBKRD_RPC_TIMEOUT_MS: " + std::string(view));
        }
        cfg.rpc_timeout = std::chrono::milliseconds{ms};
    }
    return cfg;
}

IpcBrokerClient::IpcBrokerClient(IpcClientConfig config, SocketConnector connector)
    : config_(std::move(config)),
      connector_(std::move(connector)) {}

IpcBrokerClient::~IpcBrokerClient() {
    std::lock_guard lock(rpc_mutex_);
    close_rpc_locked();
}

void IpcBrokerClient::close_rpc_locked() noexcept {
    close_fd(rpc_fd_);
    rpc_read_buffer_.clear();
}

Result<void> IpcBrokerClient::ensure_rpc_connected_locked() {
    if (rpc_fd_ >= 0 && !is_peer_closed_idle_socket(rpc_fd_)) {
        return {};
    }
    close_rpc_locked();
    auto fd = connector_
        ? connector_()
        : connect_unix_socket(config_.socket_path, config_.rpc_timeout);
    if (!fd) return std::unexpected(fd.error());
    if (connector_ && !set_fd_flags(*fd)) {
        int raw = *fd;
        close_fd(raw);
        return std::unexpected(errno_message("failed to configure custom IPC socket", errno));
    }
    rpc_fd_ = *fd;
    return {};
}

Result<nlohmann::json> IpcBrokerClient::rpc_call(const nlohmann::json& request) {
    std::string wire = request.dump();
    wire.push_back('\n');

    std::lock_guard lock(rpc_mutex_);
    if (auto conn = ensure_rpc_connected_locked(); !conn) {
        return std::unexpected(conn.error());
    }

    const auto deadline = Clock::now() + config_.rpc_timeout;
    if (auto wr = write_all_timed(rpc_fd_, wire, deadline); !wr) {
        close_rpc_locked();
        return std::unexpected(wr.error());
    }

    for (;;) {
        auto line = read_line_timed(
            rpc_fd_,
            /*wake_fd=*/-1,
            rpc_read_buffer_,
            config_.max_line_bytes,
            deadline,
            /*allow_timeout=*/false);
        if (!line) {
            close_rpc_locked();
            return std::unexpected(line.error());
        }
        if (!line->has_value() || (*line)->empty()) {
            continue;
        }
        return unwrap_rpc_envelope(**line);
    }
}

Result<HealthSnapshot> IpcBrokerClient::health() {
    auto data = rpc_call(nlohmann::json{{"cmd", "health"}});
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<HealthSnapshot>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode health response: ") + error.what());
    }
}

Result<std::vector<Position>> IpcBrokerClient::positions(bool refresh) {
    auto data = rpc_call(nlohmann::json{{"cmd", refresh ? "refresh" : "positions"}});
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<std::vector<Position>>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode positions response: ") + error.what());
    }
}

Result<RiskSnapshot> IpcBrokerClient::risk() {
    auto data = rpc_call(nlohmann::json{{"cmd", "risk"}});
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<RiskSnapshot>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode risk response: ") + error.what());
    }
}

Result<std::string> IpcBrokerClient::server_time() {
    auto data = rpc_call(nlohmann::json{{"cmd", "server_time"}});
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<std::string>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode server_time response: ") + error.what());
    }
}

Result<std::map<std::string, AccountSummary>> IpcBrokerClient::accounts(bool refresh) {
    auto data = rpc_call(nlohmann::json{{"cmd", "account"}, {"refresh", refresh}});
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<std::map<std::string, AccountSummary>>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode account response: ") + error.what());
    }
}

Result<PnLSnapshot> IpcBrokerClient::pnl(std::string_view account, bool refresh) {
    nlohmann::json req{
        {"cmd", "pnl"},
        {"refresh", refresh},
    };
    if (!account.empty()) {
        req["account"] = std::string(account);
    }
    auto data = rpc_call(req);
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<PnLSnapshot>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode pnl response: ") + error.what());
    }
}

Result<std::vector<ResolvedContract>> IpcBrokerClient::resolve_contract(const ContractSpec& contract) {
    auto data = rpc_call(nlohmann::json{
        {"cmd", "contract"},
        {"contract", contract},
    });
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<std::vector<ResolvedContract>>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode contract response: ") + error.what());
    }
}

Result<QuoteSnapshot> IpcBrokerClient::quote_snapshot(
    const ContractSpec& contract,
    bool regulatory_snapshot) {
    auto data = rpc_call(nlohmann::json{
        {"cmd", "quote"},
        {"contract", contract},
        {"stream", false},
        {"regulatory_snapshot", regulatory_snapshot},
    });
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<QuoteSnapshot>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode quote snapshot: ") + error.what());
    }
}

Result<QuoteStreamHandle> IpcBrokerClient::subscribe_quote(const QuoteSubscription& sub) {
    nlohmann::json req{
        {"cmd", "quote"},
        {"contract", sub.contract},
    };
    if (!sub.tick_by_tick.empty()) {
        req["tick_by_tick"] = sub.tick_by_tick;
        req["number_of_ticks"] = sub.number_of_ticks;
        req["ignore_size"] = sub.ignore_size;
    } else {
        req["stream"] = true;
        if (!sub.generic_ticks.empty()) {
            req["generic_ticks"] = sub.generic_ticks;
        }
    }
    auto data = rpc_call(req);
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<QuoteStreamHandle>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode quote stream handle: ") + error.what());
    }
}

Result<void> IpcBrokerClient::unsubscribe_quote(int req_id) {
    auto data = rpc_call(nlohmann::json{
        {"cmd", "quote"},
        {"unsubscribe", true},
        {"req_id", req_id},
    });
    if (!data) return std::unexpected(data.error());
    return {};
}

Result<BarsResponse> IpcBrokerClient::fetch_bars(const BarsRequest& req) {
    auto data = rpc_call(nlohmann::json{
        {"cmd", "bars"},
        {"contract", req.contract},
        {"end_date_time", req.end_date_time},
        {"duration", req.duration},
        {"bar_size", req.bar_size},
        {"what_to_show", req.what_to_show},
        {"use_rth", req.use_rth},
        {"format_date", req.format_date},
        {"keep_up_to_date", req.keep_up_to_date},
    });
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<BarsResponse>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode bars response: ") + error.what());
    }
}

Result<void> IpcBrokerClient::unsubscribe_bars(int req_id) {
    auto data = rpc_call(nlohmann::json{
        {"cmd", "bars"},
        {"unsubscribe", true},
        {"req_id", req_id},
    });
    if (!data) return std::unexpected(data.error());
    return {};
}

Result<PlaceOrderResult> IpcBrokerClient::place_order(const OrderRequest& req) {
    nlohmann::json payload = req;
    payload["cmd"] = "place_order";
    auto data = rpc_call(payload);
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<PlaceOrderResult>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode place_order response: ") + error.what());
    }
}

Result<CancelOrderResult> IpcBrokerClient::cancel_order(long order_id) {
    auto data = rpc_call(nlohmann::json{
        {"cmd", "cancel_order"},
        {"order_id", order_id},
    });
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<CancelOrderResult>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode cancel_order response: ") + error.what());
    }
}

Result<void> IpcBrokerClient::global_cancel() {
    auto data = rpc_call(nlohmann::json{{"cmd", "global_cancel"}});
    if (!data) return std::unexpected(data.error());
    return {};
}

Result<std::vector<OrderRecord>> IpcBrokerClient::open_orders(bool refresh, bool all) {
    auto data = rpc_call(nlohmann::json{
        {"cmd", "open_orders"},
        {"refresh", refresh},
        {"all", all},
    });
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<std::vector<OrderRecord>>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode open_orders response: ") + error.what());
    }
}

Result<std::vector<ExecutionRecord>> IpcBrokerClient::executions(
    const ExecutionsFilter& filter,
    bool refresh) {
    nlohmann::json req{
        {"cmd", "executions"},
        {"refresh", refresh},
        {"client_id", filter.client_id},
        {"account", filter.account},
        {"time", filter.time},
        {"symbol", filter.symbol},
        {"sec_type", filter.sec_type},
        {"exchange", filter.exchange},
        {"side", filter.side},
    };
    auto data = rpc_call(req);
    if (!data) return std::unexpected(data.error());
    try {
        return data->get<std::vector<ExecutionRecord>>();
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to decode executions response: ") + error.what());
    }
}

Result<std::unique_ptr<EventStream>> IpcBrokerClient::subscribe_events(
    const std::vector<std::string>& topics,
    const std::vector<std::string>& symbols) {
    auto fd = connector_
        ? connector_()
        : connect_unix_socket(config_.socket_path, config_.rpc_timeout);
    if (!fd) return std::unexpected(fd.error());
    if (connector_ && !set_fd_flags(*fd)) {
        int raw = *fd;
        close_fd(raw);
        return std::unexpected(errno_message("failed to configure custom stream socket", errno));
    }

    int sub_fd = *fd;
    nlohmann::json req{{"cmd", "subscribe"}};
    if (!topics.empty()) req["topics"] = topics;
    if (!symbols.empty()) req["symbols"] = symbols;

    std::string wire = req.dump();
    wire.push_back('\n');

    const auto deadline = Clock::now() + config_.rpc_timeout;
    if (auto wr = write_all_timed(sub_fd, wire, deadline); !wr) {
        close_fd(sub_fd);
        return std::unexpected(wr.error());
    }

    std::string buffer;
    for (;;) {
        auto line = read_line_timed(
            sub_fd,
            /*wake_fd=*/-1,
            buffer,
            config_.max_line_bytes,
            deadline,
            /*allow_timeout=*/false);
        if (!line) {
            close_fd(sub_fd);
            return std::unexpected(line.error());
        }
        if (!line->has_value() || (*line)->empty()) {
            continue;
        }
        auto ack = unwrap_rpc_envelope(**line);
        if (!ack) {
            close_fd(sub_fd);
            return std::unexpected(ack.error());
        }
        return std::make_unique<IpcEventStream>(sub_fd, std::move(buffer), config_.max_line_bytes);
    }
}

} // namespace strategy
