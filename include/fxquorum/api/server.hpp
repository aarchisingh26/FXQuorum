#pragma once

#include "fxquorum/api/router.hpp"
#include "fxquorum/engine/observer.hpp"

#include <memory>

namespace fxq {

struct ServerOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    int io_threads = 2;
    std::size_t max_sse_subscribers = 32;
    std::size_t sse_queue_limit = 16;
    Millis read_header_timeout{5000};
    Millis idle_timeout{30000};
    Millis write_timeout{5000};
    Millis sse_heartbeat{15000};
};

struct ServerStats {
    std::size_t sse_subscribers = 0;
    std::uint64_t sse_dropped_slow = 0;
    std::uint64_t sse_disconnected = 0;
    std::uint64_t sse_rejected_full = 0;
};

class RequestObserver {
public:
    virtual ~RequestObserver() = default;
    virtual void on_request(std::string_view route, unsigned status, Nanos elapsed) = 0;
};

class HttpServer final : public EngineObserver {
public:
    HttpServer(ApiContext context, ServerOptions options, RequestObserver* requests = nullptr);
    ~HttpServer() override;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void start();
    void stop();
    std::uint16_t port() const;
    ServerStats stats() const;

    void on_publish(const std::shared_ptr<const SnapshotBundle>& bundle) override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}
