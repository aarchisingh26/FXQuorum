#include "../unit/test_support.hpp"
#include "fxquorum/api/server.hpp"
#include "fxquorum/engine/engine.hpp"
#include "fxquorum/engine/runner.hpp"
#include "fxquorum/feed/live_feed.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <thread>

using namespace fxq;
using namespace fxq::test;
using namespace std::chrono_literals;
namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = net::ip::tcp;

namespace {

template <class Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit = 5s) {
    auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

struct Response {
    unsigned status = 0;
    std::string body;
    std::string cache_control;
    std::string content_type;
};

Response http_get(std::uint16_t port, const std::string& target,
                  http::verb verb = http::verb::get) {
    net::io_context ioc;
    beast::tcp_stream stream(ioc);
    stream.connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), port));
    http::request<http::empty_body> req{verb, target, 11};
    req.set(http::field::host, "localhost");
    http::write(stream, req);
    beast::flat_buffer buf;
    http::response<http::string_body> res;
    http::read(stream, buf, res);
    beast::error_code ec;
    stream.socket().shutdown(tcp::socket::shutdown_both, ec);
    return {res.result_int(), res.body(), std::string(res[http::field::cache_control]),
            std::string(res[http::field::content_type])};
}

class ServerTest : public ::testing::Test {
protected:
    SystemClock clock;
    SnapshotStore store;
    ApiCounters counters;
    ApiContext ctx{default_config(), store, clock,   [] { return true; },
                   nullptr,          2s,    nullptr, &counters};
    ServerOptions opts = [] {
        ServerOptions o;
        o.port = 0;
        o.max_sse_subscribers = 2;
        o.sse_queue_limit = 4;
        o.write_timeout = 500ms;
        return o;
    }();
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<Engine> engine;
    std::unique_ptr<EngineRunner> runner;
    std::unique_ptr<LiveFeeds> feeds;

    void start(bool with_feeds) {
        server = std::make_unique<HttpServer>(ctx, opts);
        engine = std::make_unique<Engine>(default_config(), SpotPolicy::StrictQuorum, "it", store,
                                          server.get());
        runner = std::make_unique<EngineRunner>(*engine, clock, 4096, 5ms);
        server->start();
        runner->start();
        if (with_feeds) {
            feeds = std::make_unique<LiveFeeds>(default_config(), *runner, clock, 3);
            feeds->start();
        }
    }

    void TearDown() override {
        if (feeds) {
            feeds->stop();
        }
        if (runner) {
            runner->stop();
        }
        if (server) {
            server->stop();
        }
    }
};

}

TEST_F(ServerTest, ServesQuotesForwardsAndErrors) {
    start(true);
    auto port = server->port();
    ASSERT_TRUE(eventually([&] {
        auto r = http_get(port, "/v1/quotes/EUR/USD");
        return nlohmann::json::parse(r.body)["status"] == "HEALTHY";
    }));
    auto q = http_get(port, "/v1/quotes/EUR/USD");
    EXPECT_EQ(q.status, 200u);
    EXPECT_EQ(q.cache_control, "no-store");
    EXPECT_EQ(q.content_type, "application/json");
    ASSERT_TRUE(eventually([&] {
        return nlohmann::json::parse(
                   http_get(port, "/v1/forwards/EUR/USD?days=90").body)["available"] == true;
    }));
    EXPECT_EQ(http_get(port, "/v1/quotes/GBP/USD").status, 404u);
    EXPECT_EQ(http_get(port, "/v1/forwards/EUR/USD?days=0").status, 400u);
    EXPECT_EQ(http_get(port, "/v1/pairs", http::verb::post).status, 405u);
    EXPECT_EQ(http_get(port, "/readyz").status, 200u);
}

TEST_F(ServerTest, ConcurrentReaders) {
    start(true);
    auto port = server->port();
    std::atomic<int> failures{0};
    std::vector<std::jthread> clients;
    for (int c = 0; c < 4; ++c) {
        clients.emplace_back([&] {
            for (int i = 0; i < 25; ++i) {
                auto r = http_get(port, i % 2 ? "/v1/quotes/USD/JPY" : "/v1/providers");
                if (r.status != 200 || !nlohmann::json::accept(r.body)) {
                    ++failures;
                }
            }
        });
    }
    clients.clear();
    EXPECT_EQ(failures.load(), 0);
}

TEST_F(ServerTest, SseStreamsSnapshotsAndCleansUp) {
    opts.sse_queue_limit = ServerOptions{}.sse_queue_limit;
    start(true);
    auto port = server->port();
    {
        net::io_context ioc;
        tcp::socket sock(ioc);
        sock.connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), port));
        std::string req = "GET /v1/events HTTP/1.1\r\nHost: x\r\n\r\n";
        net::write(sock, net::buffer(req));
        std::string received;
        std::array<char, 4096> buf{};
        auto deadline = std::chrono::steady_clock::now() + 5s;
        boost::system::error_code ec;
        while (received.find("event: forward") == std::string::npos &&
               std::chrono::steady_clock::now() < deadline) {
            auto n = sock.read_some(net::buffer(buf), ec);
            received.append(buf.data(), n);
            if (ec) {
                break;
            }
        }
        auto st = server->stats();
        ASSERT_FALSE(ec) << ec.message() << " dropped_slow=" << st.sse_dropped_slow
                         << " disconnected=" << st.sse_disconnected
                         << " rejected=" << st.sse_rejected_full << " bytes=" << received.size()
                         << "\n"
                         << received.substr(0, 600);
        EXPECT_NE(received.find("text/event-stream"), std::string::npos);
        EXPECT_NE(received.find("event: quote"), std::string::npos);
        EXPECT_NE(received.find("event: forward"), std::string::npos);
        st = server->stats();
        EXPECT_EQ(st.sse_subscribers, 1u);
        EXPECT_EQ(st.sse_dropped_slow, 0u);
    }
    EXPECT_TRUE(eventually([&] { return server->stats().sse_subscribers == 0; }));
}

TEST_F(ServerTest, SubscriberLimitReturns503) {
    start(false);
    auto port = server->port();
    net::io_context ioc;
    std::vector<tcp::socket> held;
    for (int i = 0; i < 2; ++i) {
        held.emplace_back(ioc);
        held.back().connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), port));
        net::write(held.back(),
                   net::buffer(std::string("GET /v1/events HTTP/1.1\r\nHost: x\r\n\r\n")));
    }
    ASSERT_TRUE(eventually([&] { return server->stats().sse_subscribers == 2; }));
    EXPECT_EQ(http_get(port, "/v1/events").status, 503u);
    EXPECT_EQ(server->stats().sse_rejected_full, 1u);
}

TEST_F(ServerTest, SlowSubscriberIsDroppedWithoutBlockingEngine) {
    start(false);
    auto port = server->port();
    net::io_context ioc;
    tcp::socket slow(ioc);
    slow.open(tcp::v4());
    slow.set_option(net::socket_base::receive_buffer_size(1024));
    slow.connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), port));
    net::write(slow, net::buffer(std::string("GET /v1/events HTTP/1.1\r\nHost: x\r\n\r\n")));
    ASSERT_TRUE(eventually([&] { return server->stats().sse_subscribers == 1; }));

    auto start_time = std::chrono::steady_clock::now();
    std::uint64_t seq = 0;
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        runner->submit(SourceConnected{s, "s" + std::to_string(s), clock.now()});
    }
    ASSERT_TRUE(eventually(
        [&] {
            ++seq;
            for (SourceIndex s = 0; s < kSourceCount; ++s) {
                Quote q;
                q.source = s;
                q.session_id = "s" + std::to_string(s);
                q.sequence = seq;
                q.source_time = q.received_at = clock.now();
                q.bid = 108498 + static_cast<std::int64_t>(seq % 3);
                q.ask = q.bid + 4;
                runner->submit(QuoteReceived{q});
            }
            std::this_thread::sleep_for(1ms);
            return server->stats().sse_dropped_slow >= 1;
        },
        10s));
    EXPECT_LT(std::chrono::steady_clock::now() - start_time, 10s);
    EXPECT_EQ(runner->overloads(), 0u);
    EXPECT_TRUE(eventually([&] { return server->stats().sse_subscribers == 0; }));
}
