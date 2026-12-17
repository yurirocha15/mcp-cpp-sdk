#pragma once

#include <mcp/core/async_fwd.hpp>
#include <mcp/core/constants.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>

namespace mcp {

class StreamableHttpSessionManager;

/**
 * @brief What Server::run_http() runs with, and how it shuts down.
 *
 * @details A shutdown starts on SIGINT, SIGTERM, Server::stop() or when the listener fails, and
 * runs these steps:
 *
 * 1. @ref on_drain_start is called.
 * 2. The session manager drains, as StreamableHttpSessionManager::drain() describes, and the run
 *    waits until no request is being served, for @ref drain_timeout at most. An HTTP+SSE session
 *    counts until its requests are answered, and its stream ends then.
 * 3. @ref on_shutdown is awaited. The connections stay open meanwhile, so an answer a handler
 *    produces while it runs is delivered.
 * 4. The run waits again until no request is being served.
 * 5. The manager closes, and run_http() returns once the handlers still running have finished.
 *
 * @ref shutdown_timeout, measured from the start of the shutdown, ends every step at once: what
 * is unfinished by then is abandoned, which includes an @ref on_shutdown that does not return. A
 * timeout beyond ten years waits ten years.
 */
struct HttpRunOptions {
    /**
     * @brief The number of threads that run the event loop: the calling thread and
     *        `io_threads - 1` threads that run_http() starts and joins before it returns.
     *
     * @details With more than one, coroutine handlers run at the same time on different threads,
     * so what they share needs its own synchronization. With @ref loop_per_thread, run_http()
     * starts `io_threads` threads instead. Server::sync() refuses on each of these threads.
     *
     * @throws std::invalid_argument From run_http() when zero.
     */
    std::size_t io_threads{1};

    /**
     * @brief Whether each of the @ref io_threads serves connections on an event loop of its own.
     *
     * @details The calling thread's loop then accepts connections and hands them to the loops in
     * turn, as StreamableHttpSessionManager::set_connection_executors() describes, so the
     * handlers of a connection stay on one thread. Otherwise the threads share one loop, and any
     * of them runs any handler. A handler that blocks holds up the other connections of its loop;
     * Server::set_handler_executor() moves such handlers off the loops.
     * StreamableHttpSessionManager::connection_executors() names the loops.
     */
    bool loop_per_thread{false};

    /**
     * @brief How many events each session of protocol revision 2025-11-25 or earlier keeps, so
     *        that a client can resume a stream with `Last-Event-ID`.
     *
     * @details The events of every stream of the session count, answers included. A smaller value
     * holds less memory for each session; a client that resumes from an event no longer kept is
     * answered `410 Gone`.
     *
     * @throws std::invalid_argument From run_http() when zero.
     */
    std::size_t event_store_capacity{mcp::constants::event_store::g_DEFAULT_CAPACITY};

    /**
     * @brief How many bytes of events each such session keeps at most.
     *
     * @details Past it the oldest events go first, as past @ref event_store_capacity, and the
     * newest event is kept whatever its size. A session holds this much for as long as it lives,
     * so it bounds what the sessions of the run keep together with SessionLimits::max_sessions.
     *
     * @throws std::invalid_argument From run_http() when zero.
     */
    std::size_t event_store_max_bytes{mcp::constants::event_store::g_DEFAULT_MAX_BYTES};

    /// Called once, on the calling thread, before anything runs, to call the manager's setters.
    /// An exception it throws ends run_http() before anything is served.
    std::function<void(StreamableHttpSessionManager&)> configure;

    /// Awaited on the event loop before the manager listens, to set up what a connecting client
    /// finds, such as tools. An exception ends the run: the shutdown steps run without a listener
    /// and run_http() rethrows it. A shutdown that begins while it runs keeps the manager from
    /// listening, and run_http() returns normally even when it then throws. It is not cancelled.
    std::function<Task<void>(StreamableHttpSessionManager&)> on_start;

    /// Called once, on the event loop, when the shutdown begins. An exception it throws does not
    /// stop the shutdown: run_http() rethrows the run's first exception once the shutdown has run.
    std::function<void()> on_drain_start;

    /// Awaited on the event loop after the first wait for requests, bounded by @ref
    /// shutdown_timeout. An exception it throws does not stop the shutdown: run_http() rethrows the
    /// run's first exception once the shutdown has run.
    std::function<Task<void>()> on_shutdown;

    /// How long the first wait for requests lasts at most. Unset, half of @ref shutdown_timeout.
    /// It must not exceed @ref shutdown_timeout, and must be shorter when @ref on_shutdown is set;
    /// run_http() throws std::invalid_argument otherwise.
    std::optional<std::chrono::milliseconds> drain_timeout;

    /// How long the whole shutdown lasts at most, from its start.
    std::chrono::milliseconds shutdown_timeout{mcp::constants::shutdown::g_TIMEOUT_MS};
};

}  // namespace mcp
