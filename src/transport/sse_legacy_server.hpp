#pragma once

#include "mcp/detail/net/connection.hpp"
#include "mcp/detail/transport/http_limits.hpp"
#include "mcp/detail/transport/incoming_request.hpp"
#include "mcp/detail/transport/session_pipe.hpp"

#include <mcp/core/async.hpp>
#include <mcp/transport/sse_legacy.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcp {
class Server;
}  // namespace mcp

namespace mcp::detail {

struct StreamCounters;

/// One session of the HTTP+SSE transport: the Server that serves it, the messages it wrote that no
/// event stream has carried yet, and the principal that opened it.
///
/// The answers and related messages of the session's Server wait while the stream is behind, so a
/// client that does not read its stream stalls its own session and holds about max_bytes plus one
/// message. A message that belongs to no request does not wait: it is queued within the limits and
/// dropped, and counted, past them.
class LegacySseSession {
   public:
    /// @param max_messages Messages that may wait for the stream before writes wait.
    /// @param max_bytes Bytes that may wait for the stream or be in a write to it before writes
    ///        wait; a message is always taken while none is held, however large.
    /// @param stream_executor The strand of the connection that writes the stream.
    /// @param counters Counts the messages dropped for want of room.
    LegacySseSession(std::string session_id, std::string session_principal,
                     const boost::asio::any_io_executor& stream_executor, std::size_t max_messages,
                     std::size_t max_bytes, std::shared_ptr<StreamCounters> counters);

    const std::string id;
    /// The principal of the request that opened the stream. Only it may POST to the session.
    const std::string principal;

    std::shared_ptr<SessionPipe> pipe;
    boost::asio::any_io_executor server_strand;

    /// Queues a message for the stream. Dropped once the session has ended.
    void push(std::string message);

    /// Takes a message of the Server. An answer, or a message related to a request, is queued: the
    /// gate held its write back until there was room. Any other message is queued while the queue
    /// is under its limits and dropped, and counted, otherwise.
    void route(std::string message, bool related);

    /// Notes a request of the client that the Server has not answered, by the raw text of its id.
    void request_started(std::string key);

    /// Forgets a request the client cancelled.
    void request_cancelled(const std::string& key);

    /// Whether the session still owes its client anything: a request without an answer, or
    /// messages that no write of the stream has finished, or an end that is still being written.
    [[nodiscard]] bool working() const;

    /// Returns once the queue and the write in progress are under the limits, or the session
    /// ended.
    static Task<void> wait_for_room(std::weak_ptr<LegacySseSession> weak_session);

    /// Whether a write of the session's Server waits for the stream.
    [[nodiscard]] bool behind() const;

    /// Ends the session: the stream writes what is queued, then finishes.
    void end();

    /// The timer the connection serving the stream waits on; push() and end() cancel it.
    [[nodiscard]] const std::shared_ptr<boost::asio::steady_timer>& signal() const noexcept {
        return signal_;
    }

    struct Batch {
        std::vector<std::string> messages;
        /// What the messages count for until written() is told they were written.
        std::size_t bytes{0};
        bool ended{false};
    };
    /// The queued messages and whether the session ended. Their bytes stay counted against the
    /// limits until written().
    Batch take();

    /// Releases the @p bytes of a batch whose write finished or failed.
    void written(std::size_t bytes);

    /// Drops what is queued and refuses further messages.
    void discard();

   private:
    struct Waiter {
        explicit Waiter(const boost::asio::any_io_executor& executor) : timer(executor) {
            timer.expires_at(std::chrono::steady_clock::time_point::max());
        }
        boost::asio::steady_timer timer;
    };

    void wake() const;
    void wake_waiters();
    /// Whether a write has to wait. Called with mutex_ held.
    [[nodiscard]] bool full() const noexcept;

    const std::size_t max_messages_;
    const std::size_t max_bytes_;
    mutable std::mutex mutex_;
    std::deque<std::string> queue_;
    std::size_t queued_bytes_{0};
    /// The bytes of the batches taken and not yet written.
    std::size_t in_flight_bytes_{0};
    std::vector<std::shared_ptr<Waiter>> waiters_;  // guarded by mutex_
    std::unordered_set<std::string> unanswered_;    // guarded by mutex_
    const std::shared_ptr<StreamCounters> counters_;
    bool ended_{false};
    const std::shared_ptr<boost::asio::steady_timer> signal_;
};

/// The sessions of the HTTP+SSE transport of one StreamableHttpSessionManager.
class LegacySseSessions {
   public:
    explicit LegacySseSessions(LegacySseOptions options);

    [[nodiscard]] const LegacySseOptions& options() const noexcept { return options_; }

    struct Limits {
        std::size_t max_sessions{0};
        std::size_t max_messages{0};
        std::size_t max_bytes{0};
        std::shared_ptr<StreamCounters> counters;
    };

    /// Opens a session whose Server runs on a strand of @p executor of its own. Null when the table
    /// holds @p limits.max_sessions sessions, or once closed.
    std::shared_ptr<LegacySseSession> open(const boost::asio::any_io_executor& executor,
                                           const boost::asio::any_io_executor& stream_executor,
                                           std::string principal, const Limits& limits);

    static void start(const std::shared_ptr<LegacySseSession>& session, std::unique_ptr<Server> server);

    [[nodiscard]] std::shared_ptr<LegacySseSession> find(const std::string& id) const;

    void remove(const std::string& id);

    /// Ends every session; none opens afterwards.
    void close();

    [[nodiscard]] std::size_t size() const;

    /// The sessions that still owe their client an answer or a write.
    [[nodiscard]] std::size_t working() const;

    /// Ends the sessions that owe nothing, so their streams finish.
    void end_idle();

    [[nodiscard]] static std::optional<std::string> session_id_of(std::string_view target);

    /// Writes the event stream of @p session to @p stream, with a comment every @p keepalive.
    /// Returns when the session ends or a write fails, and forgets the session. A client that
    /// closes its end of the connection ends the session. The connection does not carry another
    /// request afterwards.
    Task<void> serve(Connection& stream, const IncomingRequest& request,
                     std::shared_ptr<LegacySseSession> session, std::chrono::milliseconds keepalive,
                     const std::atomic<bool>& closed, BudgetLease& slot);

   private:
    LegacySseOptions options_;
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<LegacySseSession>> sessions_;
    bool closed_{false};
};

}  // namespace mcp::detail
