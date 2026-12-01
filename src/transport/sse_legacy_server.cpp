#include "sse_legacy_server.hpp"

#include "modern_exchange.hpp"

#include "mcp/detail/async/strand_executor.hpp"
#include "mcp/detail/constants.hpp"
#include "mcp/detail/text/secure_random.hpp"

#include <mcp/server/server.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace mcp::detail {

namespace http = boost::beast::http;

namespace {

namespace sse_constants = mcp::detail::constants::sse_legacy;

/// A line break in @p data starts another `data` line, so the event stays one event.
void append_event(std::string& out, std::string_view name, std::string_view data) {
    out += "event: ";
    out += name;
    out += '\n';
    std::size_t position = 0;
    for (;;) {
        const auto end = data.find_first_of("\r\n", position);
        out += "data: ";
        out += data.substr(position, end == std::string_view::npos ? end : end - position);
        out += '\n';
        if (end == std::string_view::npos) {
            break;
        }
        position = end + 1;
        if (data[end] == '\r' && position < data.size() && data[position] == '\n') {
            ++position;
        }
    }
    out += '\n';
}

/// On the heap because GCC 11 mishandles a std::string that lives across a suspension point in a
/// coroutine frame.
struct StreamState {
    http::response<http::empty_body> header;
    std::optional<http::response_serializer<http::empty_body>> serializer;
    std::string text;
};

}  // namespace

LegacySseSession::LegacySseSession(std::string session_id, std::string session_principal,
                                   const boost::asio::any_io_executor& stream_executor,
                                   std::size_t max_messages, std::size_t max_bytes,
                                   std::shared_ptr<StreamCounters> counters)
    : id(std::move(session_id)),
      principal(std::move(session_principal)),
      max_messages_(max_messages),
      max_bytes_(max_bytes),
      counters_(std::move(counters)),
      signal_(std::make_shared<boost::asio::steady_timer>(stream_executor)) {
    signal_->expires_at(std::chrono::steady_clock::time_point::max());
}

void LegacySseSession::wake() const {
    boost::asio::dispatch(signal_->get_executor(), [signal = signal_] { (void)signal->cancel(); });
}

bool LegacySseSession::full() const noexcept {
    const auto held = queued_bytes_ + in_flight_bytes_;
    return queue_.size() >= max_messages_ || (held != 0 && held >= max_bytes_);
}

bool LegacySseSession::behind() const {
    std::scoped_lock lock(mutex_);
    return !ended_ && !waiters_.empty();
}

void LegacySseSession::wake_waiters() {
    std::vector<std::shared_ptr<Waiter>> waiters;
    {
        std::scoped_lock lock(mutex_);
        waiters.swap(waiters_);
    }
    for (auto& waiter : waiters) {
        // Posted to the waiter's executor, so the cancel lands after its wait has started.
        boost::asio::post(waiter->timer.get_executor(), [waiter] { (void)waiter->timer.cancel(); });
    }
}

Task<void> LegacySseSession::wait_for_room(std::weak_ptr<LegacySseSession> weak_session) {
    const auto executor = co_await boost::asio::this_coro::executor;
    for (;;) {
        const auto session = weak_session.lock();
        if (!session) {
            co_return;
        }
        std::shared_ptr<Waiter> waiter;
        {
            std::scoped_lock lock(session->mutex_);
            if (session->ended_ || !session->full()) {
                co_return;
            }
            waiter = std::make_shared<Waiter>(executor);
            session->waiters_.push_back(waiter);
        }
        boost::system::error_code ignored;
        co_await waiter->timer.async_wait(
            boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
}

void LegacySseSession::push(std::string message) {
    {
        std::scoped_lock lock(mutex_);
        if (ended_) {
            return;
        }
        queued_bytes_ += message.size();
        queue_.push_back(std::move(message));
    }
    wake();
}

void LegacySseSession::route(std::string message, bool related) {
    if (const auto answered = SessionPipe::answered_request(message)) {
        {
            std::scoped_lock lock(mutex_);
            unanswered_.erase(*answered);
        }
        push(std::move(message));
        return;
    }
    if (related) {
        push(std::move(message));
        return;
    }
    {
        std::scoped_lock lock(mutex_);
        if (ended_) {
            return;
        }
        // A message is queued while none is, however large, as the gate does for the others.
        if (queue_.size() >= max_messages_ ||
            (queued_bytes_ != 0 && queued_bytes_ + message.size() > max_bytes_)) {
            if (counters_) {
                counters_->dropped_notifications.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        queued_bytes_ += message.size();
        queue_.push_back(std::move(message));
    }
    wake();
}

void LegacySseSession::request_started(std::string key) {
    std::scoped_lock lock(mutex_);
    unanswered_.insert(std::move(key));
}

void LegacySseSession::request_cancelled(const std::string& key) {
    std::scoped_lock lock(mutex_);
    unanswered_.erase(key);
}

bool LegacySseSession::working() const {
    std::scoped_lock lock(mutex_);
    return !unanswered_.empty() || !queue_.empty() || in_flight_bytes_ != 0 || ended_;
}

void LegacySseSession::end() {
    {
        std::scoped_lock lock(mutex_);
        ended_ = true;
    }
    wake();
    wake_waiters();
}

LegacySseSession::Batch LegacySseSession::take() {
    Batch batch;
    std::scoped_lock lock(mutex_);
    batch.messages.reserve(queue_.size());
    for (auto& message : queue_) {
        batch.messages.push_back(std::move(message));
    }
    queue_.clear();
    batch.bytes = std::exchange(queued_bytes_, 0);
    in_flight_bytes_ += batch.bytes;
    batch.ended = ended_;
    return batch;
}

void LegacySseSession::written(std::size_t bytes) {
    std::unique_lock lock(mutex_);
    in_flight_bytes_ -= std::min(bytes, in_flight_bytes_);
    lock.unlock();
    wake_waiters();
}

void LegacySseSession::discard() {
    {
        std::scoped_lock lock(mutex_);
        ended_ = true;
        queue_.clear();
        queued_bytes_ = 0;
        in_flight_bytes_ = 0;
        unanswered_.clear();
    }
    wake();
    wake_waiters();
}

LegacySseSessions::LegacySseSessions(LegacySseOptions options) : options_(std::move(options)) {}

std::shared_ptr<LegacySseSession> LegacySseSessions::open(
    const boost::asio::any_io_executor& executor, const boost::asio::any_io_executor& stream_executor,
    std::string principal, const Limits& limits) {
    auto session = std::make_shared<LegacySseSession>(
        generate_secure_session_id(), std::move(principal), stream_executor, limits.max_messages,
        limits.max_bytes, limits.counters);
    session->server_strand = make_strand_executor(executor);
    // Weak, so a removed session routes nothing more.
    const std::weak_ptr<LegacySseSession> weak = session;
    session->pipe = std::make_shared<SessionPipe>(
        session->server_strand,
        [weak](std::string message, const std::string* related_request) {
            if (auto alive = weak.lock()) {
                alive->route(std::move(message), related_request != nullptr);
            }
        },
        [weak] {
            if (auto alive = weak.lock()) {
                alive->end();
            }
        },
        [weak] { return LegacySseSession::wait_for_room(weak); }, session->principal);
    {
        std::unique_lock lock(mutex_);
        if (closed_ || sessions_.size() >= limits.max_sessions) {
            lock.unlock();
            session->pipe->close();
            return nullptr;
        }
        sessions_.emplace(session->id, session);
    }
    return session;
}

void LegacySseSessions::start(const std::shared_ptr<LegacySseSession>& session,
                              std::unique_ptr<Server> server) {
    boost::asio::co_spawn(
        session->signal()->get_executor(),
        [srv = std::move(server), transport = std::shared_ptr<ITransport>(session->pipe),
         exec = session->server_strand]() mutable -> boost::asio::awaitable<void> {
            co_await srv->run(std::move(transport), exec);
        },
        boost::asio::detached);
}

std::shared_ptr<LegacySseSession> LegacySseSessions::find(const std::string& id) const {
    std::shared_lock lock(mutex_);
    const auto found = sessions_.find(id);
    return found == sessions_.end() ? nullptr : found->second;
}

void LegacySseSessions::remove(const std::string& id) {
    std::shared_ptr<LegacySseSession> session;
    {
        std::unique_lock lock(mutex_);
        const auto found = sessions_.find(id);
        if (found == sessions_.end()) {
            return;
        }
        session = std::move(found->second);
        sessions_.erase(found);
    }
    session->end();
    session->discard();
    session->pipe->close();
}

void LegacySseSessions::close() {
    std::unordered_map<std::string, std::shared_ptr<LegacySseSession>> sessions;
    {
        std::unique_lock lock(mutex_);
        closed_ = true;
        sessions.swap(sessions_);
    }
    for (const auto& entry : sessions) {
        entry.second->end();
        entry.second->discard();
        entry.second->pipe->close();
    }
}

std::size_t LegacySseSessions::size() const {
    std::shared_lock lock(mutex_);
    return sessions_.size();
}

std::size_t LegacySseSessions::working() const {
    std::shared_lock lock(mutex_);
    return static_cast<std::size_t>(
        std::ranges::count_if(sessions_, [](const auto& entry) { return entry.second->working(); }));
}

void LegacySseSessions::end_idle() {
    std::vector<std::shared_ptr<LegacySseSession>> idle;
    {
        std::shared_lock lock(mutex_);
        for (const auto& entry : sessions_) {
            if (!entry.second->working()) {
                idle.push_back(entry.second);
            }
        }
    }
    for (const auto& session : idle) {
        session->end();
    }
}

std::optional<std::string> LegacySseSessions::session_id_of(std::string_view target) {
    const auto question = target.find('?');
    if (question == std::string_view::npos) {
        return std::nullopt;
    }
    auto query = target.substr(question + 1);
    query = query.substr(0, query.find('#'));
    constexpr auto name = sse_constants::g_SESSION_ID_PARAMETER;
    while (!query.empty()) {
        const auto ampersand = query.find('&');
        const auto pair = query.substr(0, ampersand);
        if (pair.size() > name.size() + 1 && pair.starts_with(name) && pair[name.size()] == '=') {
            return std::string(pair.substr(name.size() + 1));
        }
        if (ampersand == std::string_view::npos) {
            break;
        }
        query.remove_prefix(ampersand + 1);
    }
    return std::nullopt;
}

namespace {

/// Forgets the session when the stream ends, however it ends.
class SessionRemoval {
   public:
    SessionRemoval(LegacySseSessions& sessions, std::shared_ptr<LegacySseSession> session)
        : sessions_(sessions), session_(std::move(session)) {}
    SessionRemoval(const SessionRemoval&) = delete;
    SessionRemoval& operator=(const SessionRemoval&) = delete;
    ~SessionRemoval() {
        try {
            sessions_.remove(session_->id);
        } catch (const std::exception&) {
            // Destructors must not throw.
        }
    }

   private:
    LegacySseSessions& sessions_;
    std::shared_ptr<LegacySseSession> session_;
};

/// Ends the session when the client closes its end of the connection, which a read kept pending on
/// it reports.
class ClientWatch {
   public:
    ClientWatch(Connection& stream, const std::shared_ptr<LegacySseSession>& session)
        : stream_(stream), signal_(session->signal()), state_(std::make_shared<State>()) {
        // The watch waits as long as the stream lives.
        stream_.expires_never();
        stream_.async_read_some(
            boost::asio::buffer(state_->byte),
            boost::asio::bind_executor(
                signal_->get_executor(),
                [state = state_, session](const boost::system::error_code& error, std::size_t) {
                    state->pending = false;
                    if (error && error != boost::asio::error::operation_aborted) {
                        session->end();
                    }
                    (void)session->signal()->cancel();
                }));
    }
    ClientWatch(const ClientWatch&) = delete;
    ClientWatch& operator=(const ClientWatch&) = delete;
    ~ClientWatch() {
        if (state_->pending) {
            boost::system::error_code ignored;
            (void)stream_.socket().cancel(ignored);
        }
    }

    /// Ends the read and returns once its handler has run, since the connection may go right after.
    Task<void> stop() {
        if (state_->pending) {
            boost::system::error_code ignored;
            (void)stream_.socket().cancel(ignored);
        }
        while (state_->pending) {
            signal_->expires_at(std::chrono::steady_clock::time_point::max());
            boost::system::error_code wait_error;
            co_await signal_->async_wait(
                boost::asio::redirect_error(boost::asio::use_awaitable, wait_error));
        }
    }

   private:
    struct State {
        std::array<char, 1> byte{};
        bool pending{true};
    };
    Connection& stream_;
    std::shared_ptr<boost::asio::steady_timer> signal_;
    std::shared_ptr<State> state_;
};

/// Writes @p state's text, then the session's events and keep-alive comments, until the session
/// ends, a write fails or @p closed is set.
Task<void> write_events(Connection& stream, std::shared_ptr<LegacySseSession> session,
                        std::shared_ptr<StreamState> state, std::chrono::milliseconds keepalive,
                        const std::atomic<bool>& closed) {
    boost::system::error_code error;
    co_await boost::asio::async_write(stream, http::make_chunk(boost::asio::buffer(state->text)),
                                      boost::asio::redirect_error(boost::asio::use_awaitable, error));
    if (error) {
        co_return;
    }

    for (;;) {
        auto batch = session->take();
        if (!batch.messages.empty()) {
            state->text.clear();
            for (const auto& message : batch.messages) {
                append_event(state->text, sse_constants::g_EVENT_MESSAGE, message);
            }
            // state->text holds the batch now.
            std::vector<std::string>().swap(batch.messages);
            co_await boost::asio::async_write(
                stream, http::make_chunk(boost::asio::buffer(state->text)),
                boost::asio::redirect_error(boost::asio::use_awaitable, error));
            session->written(batch.bytes);
            if (error) {
                co_return;
            }
            // More may have come while the write was suspended.
            continue;
        }
        if (batch.ended) {
            co_await boost::asio::async_write(
                stream, http::make_chunk_last(),
                boost::asio::redirect_error(boost::asio::use_awaitable, error));
            co_return;
        }
        if (closed.load(std::memory_order_acquire)) {
            co_return;
        }

        // The comment keeps intermediaries from closing an idle stream and detects a client that left.
        session->signal()->expires_after(keepalive);
        boost::system::error_code wait_error;
        co_await session->signal()->async_wait(
            boost::asio::redirect_error(boost::asio::use_awaitable, wait_error));
        if (!wait_error) {
            state->text = ": keep-alive\n\n";
            co_await boost::asio::async_write(
                stream, http::make_chunk(boost::asio::buffer(state->text)),
                boost::asio::redirect_error(boost::asio::use_awaitable, error));
            if (error) {
                co_return;
            }
        }
    }
}

}  // namespace

Task<void> LegacySseSessions::serve(Connection& stream, const IncomingRequest& request,
                                    std::shared_ptr<LegacySseSession> session,
                                    std::chrono::milliseconds keepalive,
                                    const std::atomic<bool>& closed, BudgetLease& slot) {
    const SessionRemoval removal(*this, session);
    auto state = std::make_shared<StreamState>();
    state->header = http::response<http::empty_body>{http::status::ok, request.version()};
    state->header.set(http::field::server, "mcp-cpp-sdk");
    state->header.set(http::field::content_type,
                      std::string(sse_constants::g_CONTENT_TYPE_EVENT_STREAM));
    state->header.set(http::field::cache_control, "no-cache");
    state->header.set("X-Accel-Buffering", "no");
    // The stream is the connection's last exchange.
    state->header.keep_alive(false);
    state->header.chunked(true);
    state->serializer.emplace(state->header);

    boost::system::error_code error;
    co_await http::async_write_header(stream, *state->serializer,
                                      boost::asio::redirect_error(boost::asio::use_awaitable, error));
    if (error) {
        co_return;
    }
    // An open stream holds no HttpConnectionLimits::max_requests slot.
    slot.release();

    ClientWatch watch(stream, session);
    append_event(state->text, sse_constants::g_EVENT_ENDPOINT,
                 options_.message_path + "?" + std::string(sse_constants::g_SESSION_ID_PARAMETER) +
                     "=" + session->id);
    co_await write_events(stream, session, state, keepalive, closed);
    co_await watch.stop();
}

}  // namespace mcp::detail
