#include "mcp/detail/transport/session_pipe.hpp"
#include "mcp/core/async.hpp"
#include "mcp/detail/async/strand_executor.hpp"
#include "mcp/server/server.hpp"
#include "mcp/transport/transport.hpp"
#include "support/spawn.hpp"

#include <gtest/gtest.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace session_pipe_test {

namespace {

using nlohmann::json;

struct Routed {
    std::string message;
    std::optional<std::string> related_request;
};

class SessionPipeTest : public ::testing::Test {
   protected:
    boost::asio::io_context io_;
    boost::asio::any_io_executor strand_{mcp::detail::make_strand_executor(io_.get_executor())};
    std::vector<Routed> routed_;
    int closes_{0};
    int sessions_ended_{0};
    std::shared_ptr<mcp::detail::SessionPipe> pipe_{std::make_shared<mcp::detail::SessionPipe>(
        [this](std::string message, const std::string* related_request) {
            routed_.push_back({std::move(message), related_request != nullptr
                                                       ? std::optional<std::string>(*related_request)
                                                       : std::nullopt});
        },
        [this] { ++closes_; })};

    /// Serves the pipe with a Server that counts the ends of its sessions. A test that serves
    /// closes the pipe, which ends the session and destroys the Server.
    void serve() {
        auto server = std::make_unique<mcp::Server>("session-pipe-test", "1.0.0");
        server->on_session_end([this](std::uint64_t) { ++sessions_ended_; });
        pipe_->serve(std::move(server), strand_);
    }

    /// Runs the loop until the session has nothing left to do.
    void run_until_idle() {
        io_.restart();
        io_.run();
    }

    /// The ids of the answers routed so far, in order.
    [[nodiscard]] std::vector<int> answered() const {
        std::vector<int> ids;
        for (const auto& routed : routed_) {
            ids.push_back(json::parse(routed.message).at("id").get<int>());
        }
        return ids;
    }
};

json ping(int id) { return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", "ping"}}; }

}  // namespace

TEST_F(SessionPipeTest, MessagesDeliveredTogetherAreTakenInOrder) {
    serve();
    for (int id = 1; id <= 3; ++id) {
        pipe_->deliver(ping(id));
    }
    run_until_idle();
    EXPECT_EQ(answered(), (std::vector<int>{1, 2, 3}));
    pipe_->close();
    run_until_idle();
}

TEST_F(SessionPipeTest, AMessageDeliveredToAnIdleSessionIsTaken) {
    serve();
    for (int id = 1; id <= 3; ++id) {
        pipe_->deliver(ping(id));
        run_until_idle();
        EXPECT_EQ(answered().size(), static_cast<std::size_t>(id));
    }
    pipe_->close();
    run_until_idle();
}

// The initialize delivered before close() begins the session that close() ends.
TEST_F(SessionPipeTest, CloseEndsTheSessionAfterWhatWasDeliveredAndRefusesMore) {
    serve();
    pipe_->deliver(json{{"jsonrpc", "2.0"},
                        {"id", 1},
                        {"method", "initialize"},
                        {"params",
                         {{"protocolVersion", "2025-11-25"},
                          {"capabilities", json::object()},
                          {"clientInfo", {{"name", "client"}, {"version", "1.0.0"}}}}}});
    pipe_->close();
    try {
        pipe_->deliver(ping(2));
        ADD_FAILURE() << "deliver() accepted a message after close()";
    } catch (const mcp::TransportError& error) {
        EXPECT_EQ(error.kind(), mcp::TransportError::Kind::eClosed);
    }
    run_until_idle();
    EXPECT_EQ(sessions_ended_, 1);
}

TEST_F(SessionPipeTest, WritesReachTheRouterInOrderWithTheirRequest) {
    bool refused_after_close = false;
    mcp_test::spawn_detached(strand_, [this, &refused_after_close]() -> mcp::Task<void> {
        co_await pipe_->write_message(R"({"method":"notifications/message"})");
        co_await pipe_->write_related_message(R"({"method":"notifications/progress"})", "7");
        co_await pipe_->write_message(R"({"id":7,"result":{}})");
        pipe_->close();
        try {
            co_await pipe_->write_message(R"({"method":"late"})");
        } catch (const mcp::TransportError& error) {
            refused_after_close = error.kind() == mcp::TransportError::Kind::eClosed;
        }
    });
    io_.run();
    ASSERT_EQ(routed_.size(), 3U);
    EXPECT_EQ(routed_[0].message, R"({"method":"notifications/message"})");
    EXPECT_FALSE(routed_[0].related_request.has_value());
    EXPECT_EQ(routed_[1].related_request, "7");
    EXPECT_EQ(routed_[2].message, R"({"id":7,"result":{}})");
    EXPECT_TRUE(refused_after_close);
}

TEST_F(SessionPipeTest, APipeWithoutAGateDoesNotOverlapWrites) {
    EXPECT_FALSE(pipe_->overlapping_writes());
}

TEST_F(SessionPipeTest, EitherSideClosingCallsTheHandlerOnce) {
    pipe_->close();
    pipe_->close();
    EXPECT_EQ(closes_, 1);
}

// A pipe whose gate holds the writes back until the test opens it.
class GatedSessionPipeTest : public ::testing::Test {
   protected:
    boost::asio::io_context io_;
    boost::asio::any_io_executor strand_{mcp::detail::make_strand_executor(io_.get_executor())};
    boost::asio::steady_timer gate_signal_{strand_, std::chrono::steady_clock::time_point::max()};
    boost::asio::steady_timer arrival_signal_{strand_, std::chrono::steady_clock::time_point::max()};
    bool gate_open_{false};
    int gate_entries_{0};
    std::vector<std::string> routed_;
    std::shared_ptr<mcp::detail::SessionPipe> pipe_{std::make_shared<mcp::detail::SessionPipe>(
        [this](std::string message, const std::string*) {
            routed_.push_back(std::move(message));
            arrival_signal_.cancel();
        },
        [this] { open_gate(); },
        [this]() -> mcp::Task<void> {
            ++gate_entries_;
            arrival_signal_.cancel();
            while (!gate_open_) {
                boost::system::error_code ignored;
                co_await gate_signal_.async_wait(
                    boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
            }
        })};

    void open_gate() {
        gate_open_ = true;
        boost::asio::post(strand_, [this] { gate_signal_.cancel(); });
    }

    /// Returns once a write has reached the gate, or has been routed past it.
    mcp::Task<void> wait_for_a_write() {
        while (gate_entries_ == 0 && routed_.empty()) {
            boost::system::error_code ignored;
            co_await arrival_signal_.async_wait(
                boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
        }
    }
};

constexpr const char* g_first_answer = R"({"jsonrpc":"2.0","id":1,"result":{}})";
constexpr const char* g_third_answer = R"({"jsonrpc":"2.0","id":3,"error":{"code":-1,"message":"m"}})";
constexpr const char* g_notification = R"({"jsonrpc":"2.0","method":"notifications/test"})";

// An answer waits for the gate, and so does a message related to a request.
TEST_F(GatedSessionPipeTest, AnAnswerWaitsForTheGateAndKeepsItsPlace) {
    mcp_test::spawn_detached(strand_, [this]() -> mcp::Task<void> {
        co_await pipe_->write_message(g_first_answer);
        co_await pipe_->write_related_message("second", "7");
        co_await pipe_->write_message(g_third_answer);
    });
    mcp_test::spawn_detached(strand_, [this]() -> mcp::Task<void> {
        co_await wait_for_a_write();
        EXPECT_TRUE(routed_.empty());
        open_gate();
    });
    io_.run();
    EXPECT_EQ(routed_, (std::vector<std::string>{g_first_answer, "second", g_third_answer}));
}

// A message that belongs to no request goes past a gate that holds.
TEST_F(GatedSessionPipeTest, AMessageOfNoRequestDoesNotWaitForTheGate) {
    mcp_test::spawn_detached(strand_, [this]() -> mcp::Task<void> {
        try {
            co_await pipe_->write_message(g_notification);
        } catch (const mcp::TransportError&) {
            // The write waited at the gate, and the closing below ended it.
        }
    });
    mcp_test::spawn_detached(strand_, [this]() -> mcp::Task<void> {
        co_await wait_for_a_write();
        pipe_->close();
    });
    io_.run();
    EXPECT_EQ(gate_entries_, 0);
    EXPECT_EQ(routed_, (std::vector<std::string>{g_notification}));
    EXPECT_TRUE(pipe_->overlapping_writes());
}

TEST_F(GatedSessionPipeTest, ClosingThePipeEndsAWriteThatWaits) {
    bool refused = false;
    mcp_test::spawn_detached(strand_, [this, &refused]() -> mcp::Task<void> {
        try {
            co_await pipe_->write_message(g_first_answer);
        } catch (const mcp::TransportError& error) {
            refused = error.kind() == mcp::TransportError::Kind::eClosed;
        }
    });
    mcp_test::spawn_detached(strand_, [this]() -> mcp::Task<void> {
        co_await wait_for_a_write();
        pipe_->close();
    });
    io_.run();
    EXPECT_TRUE(refused);
    EXPECT_TRUE(routed_.empty());
}

}  // namespace session_pipe_test
