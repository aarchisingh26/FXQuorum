#include "fxquorum/api/server.hpp"

#include "fxquorum/api/sse.hpp"
#include "fxquorum/api/views.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace fxq {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = net::ip::tcp;

class SseSession;

void shutdown_quietly(tcp::socket& socket, tcp::socket::shutdown_type how) {
    beast::error_code ec;
    [[maybe_unused]] auto result = socket.shutdown(how, ec);
}

struct HttpServer::Impl {
    ApiContext ctx;
    ServerOptions opts;
    RequestObserver* requests;
    net::io_context ioc;
    tcp::acceptor acceptor{ioc};
    std::vector<std::thread> threads;
    std::uint16_t bound_port = 0;

    std::mutex hub_mutex;
    std::vector<std::weak_ptr<SseSession>> sessions;
    std::shared_ptr<const SnapshotBundle> last_bundle;
    std::atomic<std::size_t> subscribers{0};
    std::atomic<std::uint64_t> dropped_slow{0};
    std::atomic<std::uint64_t> disconnected{0};
    std::atomic<std::uint64_t> rejected_full{0};

    Impl(ApiContext c, ServerOptions o, RequestObserver* r)
        : ctx(std::move(c)), opts(std::move(o)), requests(r) {}

    void accept();
    bool subscribe(beast::tcp_stream stream);
    void broadcast(const std::shared_ptr<const SnapshotBundle>& bundle);
};

class SseSession : public std::enable_shared_from_this<SseSession> {
public:
    SseSession(beast::tcp_stream stream, HttpServer::Impl* server)
        : stream_(std::move(stream)), timer_(stream_.get_executor()), server_(server) {}

    void start(std::string initial) {
        auto self = shared_from_this();
        net::dispatch(stream_.get_executor(), [self, initial = std::move(initial)]() mutable {
            self->enqueue(std::make_shared<const std::string>(
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                "Connection: keep-alive\r\nX-Accel-Buffering: no\r\n\r\n"));
            if (!initial.empty()) {
                self->enqueue(std::make_shared<const std::string>(std::move(initial)));
            }
            self->watch_peer();
            self->schedule_heartbeat();
        });
    }

    void deliver(std::shared_ptr<const std::string> message) {
        auto self = shared_from_this();
        net::post(stream_.get_executor(), [self, message = std::move(message)]() mutable {
            if (self->closed_) {
                return;
            }
            if (self->queue_.size() >= self->server_->opts.sse_queue_limit) {
                self->server_->dropped_slow.fetch_add(1, std::memory_order_relaxed);
                self->close();
                return;
            }
            self->enqueue(std::move(message));
        });
    }

private:
    void enqueue(std::shared_ptr<const std::string> message) {
        queue_.push_back(std::move(message));
        if (!writing_) {
            write_next();
        }
    }

    void write_next() {
        if (closed_ || queue_.empty()) {
            writing_ = false;
            return;
        }
        writing_ = true;
        auto self = shared_from_this();
        auto message = queue_.front();
        stream_.expires_after(server_->opts.write_timeout);
        net::async_write(stream_, net::buffer(*message),
                         [self, message](beast::error_code ec, std::size_t) {
                             self->stream_.expires_never();
                             if (ec || self->closed_) {
                                 self->close();
                                 return;
                             }
                             self->queue_.pop_front();
                             self->write_next();
                         });
    }

    void watch_peer() {
        auto self = shared_from_this();
        stream_.socket().async_read_some(net::buffer(scratch_),
                                         [self](beast::error_code ec, std::size_t) {
                                             if (ec) {
                                                 self->close();
                                             } else {
                                                 self->watch_peer();
                                             }
                                         });
    }

    void schedule_heartbeat() {
        auto self = shared_from_this();
        timer_.expires_after(server_->opts.sse_heartbeat);
        timer_.async_wait([self](beast::error_code ec) {
            if (ec || self->closed_) {
                return;
            }
            if (self->queue_.size() < self->server_->opts.sse_queue_limit) {
                self->enqueue(std::make_shared<const std::string>(": keepalive\n\n"));
            }
            self->schedule_heartbeat();
        });
    }

    void close() {
        if (closed_) {
            return;
        }
        closed_ = true;
        queue_.clear();
        timer_.cancel();
        shutdown_quietly(stream_.socket(), tcp::socket::shutdown_both);
        stream_.close();
        server_->subscribers.fetch_sub(1, std::memory_order_relaxed);
        server_->disconnected.fetch_add(1, std::memory_order_relaxed);
    }

    beast::tcp_stream stream_;
    net::steady_timer timer_;
    HttpServer::Impl* server_;
    std::deque<std::shared_ptr<const std::string>> queue_;
    std::array<char, 64> scratch_{};
    bool writing_ = false;
    bool closed_ = false;
};

class HttpSession : public std::enable_shared_from_this<HttpSession> {
public:
    HttpSession(tcp::socket socket, HttpServer::Impl* server)
        : stream_(std::move(socket)), server_(server) {}

    void start() {
        net::dispatch(stream_.get_executor(), [self = shared_from_this()] { self->read(); });
    }

private:
    void read() {
        parser_.emplace();
        parser_->header_limit(8 * 1024);
        parser_->body_limit(1024);
        buffer_.clear();
        stream_.expires_after(first_ ? server_->opts.read_header_timeout
                                     : server_->opts.idle_timeout);
        first_ = false;
        http::async_read(
            stream_, buffer_, *parser_,
            [self = shared_from_this()](beast::error_code ec, std::size_t) { self->on_read(ec); });
    }

    void on_read(beast::error_code ec) {
        if (ec == http::error::end_of_stream || ec == beast::error::timeout) {
            close();
            return;
        }
        if (ec) {
            respond(
                HttpResult{400, error_json("MALFORMED_REQUEST", "could not parse request").dump()},
                false, "other", std::chrono::steady_clock::now());
            return;
        }
        if (!parser_) {
            close();
            return;
        }
        auto started = std::chrono::steady_clock::now();
        auto& req = parser_->get();
        std::string target(req.target());
        std::string method(req.method_string());
        auto label = route_label(target);
        if (method == "GET" && target.starts_with("/v1/events") &&
            (target.size() == 10 || target[10] == '?')) {
            stream_.expires_never();
            server_->subscribe(std::move(stream_));
            return;
        }
        auto result = route_request(server_->ctx, method, target);
        respond(std::move(result), req.keep_alive(), label, started);
    }

    void respond(HttpResult result, bool keep_alive, std::string_view label,
                 std::chrono::steady_clock::time_point started) {
        auto res = std::make_shared<http::response<http::string_body>>(
            static_cast<http::status>(result.status), 11);
        res->set(http::field::server, "fxquorum");
        res->set(http::field::content_type, result.content_type);
        if (result.no_store) {
            res->set(http::field::cache_control, "no-store");
        }
        res->keep_alive(keep_alive);
        res->body() = std::move(result.body);
        res->prepare_payload();
        if (server_->requests && label != "/metrics") {
            server_->requests->on_request(label, result.status,
                                          std::chrono::steady_clock::now() - started);
        }
        stream_.expires_after(server_->opts.write_timeout);
        http::async_write(
            stream_, *res,
            [self = shared_from_this(), res, keep_alive](beast::error_code ec, std::size_t) {
                if (ec || !keep_alive) {
                    self->close();
                    return;
                }
                self->read();
            });
    }

    void close() { shutdown_quietly(stream_.socket(), tcp::socket::shutdown_send); }

    beast::tcp_stream stream_;
    beast::flat_buffer buffer_;
    std::optional<http::request_parser<http::string_body>> parser_;
    HttpServer::Impl* server_;
    bool first_ = true;
};

void HttpServer::Impl::accept() {
    acceptor.async_accept(net::make_strand(ioc),
                          [self = this](beast::error_code ec, tcp::socket socket) {
                              if (ec) {
                                  if (ec == net::error::operation_aborted) {
                                      return;
                                  }
                              } else {
                                  std::make_shared<HttpSession>(std::move(socket), self)->start();
                              }
                              self->accept();
                          });
}

bool HttpServer::Impl::subscribe(beast::tcp_stream stream) {
    std::unique_lock lock(hub_mutex);
    std::erase_if(sessions, [](const auto& w) { return w.expired(); });
    if (subscribers.load() >= opts.max_sse_subscribers) {
        lock.unlock();
        rejected_full.fetch_add(1, std::memory_order_relaxed);
        auto body = error_json("QUEUE_OVERLOAD", "too many event subscribers").dump();
        auto text = std::make_shared<std::string>(
            "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\n"
            "Cache-Control: no-store\r\nConnection: close\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\n\r\n" + body);
        auto holder = std::make_shared<beast::tcp_stream>(std::move(stream));
        holder->expires_after(opts.write_timeout);
        net::async_write(*holder, net::buffer(*text),
                         [holder, text](beast::error_code, std::size_t) {
                             shutdown_quietly(holder->socket(), tcp::socket::shutdown_both);
                         });
        return false;
    }
    auto session = std::make_shared<SseSession>(std::move(stream), this);
    std::string initial;
    if (last_bundle) {
        SseCursor cursor;
        initial = sse_full_snapshot(ctx.config, *last_bundle, ctx.clock.now(), cursor);
    }
    sessions.push_back(session);
    subscribers.fetch_add(1, std::memory_order_relaxed);
    session->start(std::move(initial));
    return true;
}

void HttpServer::Impl::broadcast(const std::shared_ptr<const SnapshotBundle>& bundle) {
    std::vector<std::shared_ptr<SseSession>> live;
    std::shared_ptr<const std::string> message;
    {
        std::lock_guard lock(hub_mutex);
        SseCursor cursor;
        if (last_bundle) {
            for (const auto& ps : last_bundle->pairs) {
                cursor.spot_versions.push_back(ps.version);
                cursor.forward_revisions.push_back(ps.forward_revision);
            }
        }
        last_bundle = bundle;
        std::erase_if(sessions, [](const auto& w) { return w.expired(); });
        if (sessions.empty()) {
            return;
        }
        auto text = sse_delta(ctx.config, *bundle, ctx.clock.now(), cursor);
        if (text.empty()) {
            return;
        }
        message = std::make_shared<const std::string>(std::move(text));
        for (const auto& w : sessions) {
            if (auto s = w.lock()) {
                live.push_back(std::move(s));
            }
        }
    }
    for (auto& s : live) {
        s->deliver(message);
    }
}

HttpServer::HttpServer(ApiContext context, ServerOptions options, RequestObserver* requests)
    : impl_(std::make_unique<Impl>(std::move(context), std::move(options), requests)) {}

HttpServer::~HttpServer() {
    stop();
}

void HttpServer::start() {
    auto address = net::ip::make_address(impl_->opts.host);
    tcp::endpoint endpoint(address, impl_->opts.port);
    impl_->acceptor.open(endpoint.protocol());
    impl_->acceptor.set_option(net::socket_base::reuse_address(true));
    impl_->acceptor.bind(endpoint);
    impl_->acceptor.listen(net::socket_base::max_listen_connections);
    impl_->bound_port = impl_->acceptor.local_endpoint().port();
    impl_->accept();
    for (int i = 0; i < std::max(1, impl_->opts.io_threads); ++i) {
        impl_->threads.emplace_back([impl = impl_.get()] { impl->ioc.run(); });
    }
}

void HttpServer::stop() {
    if (!impl_ || impl_->threads.empty()) {
        return;
    }
    impl_->ioc.stop();
    for (auto& t : impl_->threads) {
        t.join();
    }
    impl_->threads.clear();
    beast::error_code ignored;
    [[maybe_unused]] auto closed = impl_->acceptor.close(ignored);
    std::lock_guard lock(impl_->hub_mutex);
    impl_->sessions.clear();
    impl_->subscribers.store(0);
}

std::uint16_t HttpServer::port() const {
    return impl_->bound_port;
}

ServerStats HttpServer::stats() const {
    return {impl_->subscribers.load(), impl_->dropped_slow.load(), impl_->disconnected.load(),
            impl_->rejected_full.load()};
}

void HttpServer::on_publish(const std::shared_ptr<const SnapshotBundle>& bundle) {
    impl_->broadcast(bundle);
}

}
