#include "mcp/detail/server/run_control.hpp"
#include "mcp/detail/transport/manager_run.hpp"
#include "run_signals.hpp"

#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/server/http_run_options.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/http_session_manager.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/strand.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mcp {

namespace {

using LoopStrand = boost::asio::strand<boost::asio::io_context::executor_type>;
using LoopWork = boost::asio::executor_work_guard<boost::asio::io_context::executor_type>;

/// The event loops of one run_http(): the calling thread's, and with
/// HttpRunOptions::loop_per_thread one for each thread the run starts, which serve the
/// connections the calling thread's accepts. Those are kept running until release(), and the
/// calling thread's until they have all ended, as their handlers may still hand work to it.
class RunLoops {
   public:
    RunLoops(boost::asio::io_context& main,
             const std::vector<std::unique_ptr<boost::asio::io_context>>& own)
        : main_(main), running_(own.size()) {
        all_.push_back(&main);
        for (const auto& loop : own) {
            all_.push_back(loop.get());
            own_work_.push_back(boost::asio::make_work_guard(*loop));
        }
        if (!own.empty()) {
            main_work_.emplace(boost::asio::make_work_guard(main));
        }
    }

    /// Every loop, the calling thread's first.
    [[nodiscard]] const std::vector<boost::asio::io_context*>& all() const { return all_; }

    /// The loops the threads past the calling one run, each its own.
    [[nodiscard]] std::vector<boost::asio::io_context*> own() const {
        return {std::next(all_.begin()), all_.end()};
    }

    /// Lets the loops of the other threads end once they run out of work. Called on the calling
    /// thread's loop.
    void release() { own_work_.clear(); }

    /// Called by the thread of one of own() once its loop has ended.
    void ended() {
        if (running_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            boost::asio::post(main_, [this] { main_work_.reset(); });
        }
    }

    void stop() {
        for (auto* loop : all_) {
            loop->stop();
        }
    }

   private:
    boost::asio::io_context& main_;
    std::vector<boost::asio::io_context*> all_;
    std::vector<LoopWork> own_work_;
    /// Touched on the calling thread only.
    std::optional<LoopWork> main_work_;
    std::atomic<std::size_t> running_;
};

/// What one run_http() call shares between the coroutines that serve and shut down. The members
/// after `strand` are touched on the strand only.
struct HttpRun {
    HttpRun(HttpRunOptions options_arg, std::shared_ptr<StreamableHttpSessionManager> manager_arg,
            RunLoops& loops_arg, LoopStrand strand_arg, boost::asio::signal_set& signals_arg,
            detail::ShutdownDeadline& deadline_arg)
        : options(std::move(options_arg)),
          manager(std::move(manager_arg)),
          loops(loops_arg),
          strand(std::move(strand_arg)),
          signals(signals_arg),
          deadline(deadline_arg) {}

    const HttpRunOptions options;
    const std::shared_ptr<StreamableHttpSessionManager> manager;
    RunLoops& loops;
    /// Runs the coroutines of the run, and the signal handler, one at a time.
    LoopStrand strand;
    boost::asio::signal_set& signals;
    detail::ShutdownDeadline& deadline;

    bool shutting_down{false};
    /// The first failure of the run, which run_http() rethrows once the shutdown has run.
    std::exception_ptr failure;

    void record(std::exception_ptr error) {
        if (error && !failure) {
            failure = std::move(error);
        }
    }
};

/// Runs the shutdown steps that HttpRunOptions describes.
Task<void> shut_down(std::shared_ptr<HttpRun> run) {
    const auto& options = run->options;
    const auto began = std::chrono::steady_clock::now();
    const auto drain_timeout = options.drain_timeout.value_or(options.shutdown_timeout / 2);

    if (options.on_drain_start) {
        try {
            options.on_drain_start();
        } catch (...) {
            run->record(std::current_exception());
        }
    }

    auto first_wait = run->manager->drain(drain_timeout);
    co_await std::move(first_wait);

    if (options.on_shutdown) {
        std::exception_ptr failure;
        try {
            auto work = options.on_shutdown();
            co_await std::move(work);
        } catch (...) {
            failure = std::current_exception();
        }
        run->record(std::move(failure));
    }

    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
    const auto remaining =
        std::max(std::chrono::milliseconds::zero(), options.shutdown_timeout - elapsed);
    auto second_wait = run->manager->drain(remaining);
    co_await std::move(second_wait);

    run->signals.cancel();
    run->manager->close();
    run->loops.release();
}

/// Starts the shutdown once, and with it the deadline of shutdown_timeout.
void begin_shutdown(const std::shared_ptr<HttpRun>& run) {
    boost::asio::post(run->strand, [run] {
        if (run->shutting_down) {
            return;
        }
        run->shutting_down = true;
        run->deadline.start(run->loops.all(), run->options.shutdown_timeout);
        boost::asio::co_spawn(run->strand, shut_down(run), boost::asio::detached);
    });
}

/// Runs on_start, then listens until the listener ends, which starts the shutdown.
Task<void> serve(std::shared_ptr<HttpRun> run) {
    bool started = true;
    if (run->options.on_start) {
        try {
            auto starting = run->options.on_start(*run->manager);
            co_await std::move(starting);
        } catch (...) {
            // A shutdown that began while on_start ran ends the run normally, also when on_start
            // fails because the shutdown closed what it waited on.
            if (!run->shutting_down) {
                run->record(std::current_exception());
            }
            started = false;
        }
    }
    if (started && !run->shutting_down) {
        try {
            auto listening = run->manager->listen();
            co_await std::move(listening);
        } catch (...) {
            run->record(std::current_exception());
        }
    }
    // The listener is gone, whether it was closed or failed; nothing new can arrive.
    run->signals.cancel();
    begin_shutdown(run);
}

/// The loop threads a run starts besides the calling one, stopped and joined when it ends.
class LoopThreads {
   public:
    /// Starts a thread for each loop of RunLoops::own(), or else @p shared threads that run the
    /// calling thread's loop with it.
    LoopThreads(RunLoops& loops, detail::RunControl::Registration& registration, std::size_t shared)
        : loops_(loops) {
        const auto own = loops.own();
        if (own.empty()) {
            for (std::size_t i = 0; i < shared; ++i) {
                start(*loops.all().front(), registration, false);
            }
        }
        for (auto* loop : own) {
            start(*loop, registration, true);
        }
    }

    ~LoopThreads() {
        loops_.stop();
        join();
    }

    LoopThreads(const LoopThreads&) = delete;
    LoopThreads& operator=(const LoopThreads&) = delete;
    LoopThreads(LoopThreads&&) = delete;
    LoopThreads& operator=(LoopThreads&&) = delete;

    void join() {
        for (auto& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    [[nodiscard]] std::exception_ptr failure() {
        const std::scoped_lock lock(mutex_);
        return failure_;
    }

   private:
    void start(boost::asio::io_context& loop, detail::RunControl::Registration& registration,
               bool own) {
        threads_.emplace_back([this, &loop, &registration, own] {
            registration.add_loop_thread();
            try {
                loop.run();
            } catch (...) {
                {
                    const std::scoped_lock lock(mutex_);
                    if (!failure_) {
                        failure_ = std::current_exception();
                    }
                }
                loops_.stop();
            }
            if (own) {
                loops_.ended();
            }
        });
    }

    RunLoops& loops_;
    std::vector<std::thread> threads_;
    std::mutex mutex_;
    std::exception_ptr failure_;
};

void check_options(const HttpRunOptions& options) {
    if (options.io_threads == 0) {
        throw std::invalid_argument("HttpRunOptions::io_threads must be at least 1");
    }
    if (options.event_store_capacity == 0) {
        throw std::invalid_argument("HttpRunOptions::event_store_capacity must be at least 1");
    }
    if (options.event_store_max_bytes == 0) {
        throw std::invalid_argument("HttpRunOptions::event_store_max_bytes must be at least 1");
    }
    if (options.shutdown_timeout < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("HttpRunOptions::shutdown_timeout must not be negative");
    }
    if (options.drain_timeout) {
        if (*options.drain_timeout < std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("HttpRunOptions::drain_timeout must not be negative");
        }
        if (*options.drain_timeout > options.shutdown_timeout) {
            throw std::invalid_argument(
                "HttpRunOptions::drain_timeout must not be longer than shutdown_timeout");
        }
        if (options.on_shutdown && *options.drain_timeout == options.shutdown_timeout) {
            throw std::invalid_argument(
                "HttpRunOptions::drain_timeout must be shorter than shutdown_timeout when on_shutdown "
                "is set");
        }
    }
}

}  // namespace

void Server::run_http(const std::string& host, uint16_t port,
                      const std::function<void(StreamableHttpSessionManager&)>& configure) {
    HttpRunOptions options;
    options.configure = configure;
    run_http(host, port, options);
}

void Server::run_http(const std::string& host, uint16_t port, const HttpRunOptions& options) {
    check_options(options);

    auto loop = std::make_unique<boost::asio::io_context>();
    std::vector<std::unique_ptr<boost::asio::io_context>> own_loops;
    if (options.loop_per_thread) {
        for (std::size_t i = 0; i < options.io_threads; ++i) {
            own_loops.push_back(std::make_unique<boost::asio::io_context>(1));
        }
    }
    std::exception_ptr ep;
    {
        // What the run uses is destroyed at the end of this block, before its loops, which
        // detail::destroy_loop() destroys.
        boost::asio::io_context& io_ctx = *loop;
        const Executor executor(io_ctx.get_executor());
        RunLoops loops(io_ctx, own_loops);

        auto manager = std::make_shared<StreamableHttpSessionManager>(
            executor, host, port, *this, options.event_store_capacity, options.event_store_max_bytes);
        detail::leave_stop_to_run(*manager);
        if (!own_loops.empty()) {
            std::vector<Executor> connection_executors;
            for (auto* each : loops.own()) {
                connection_executors.emplace_back(each->get_executor());
            }
            manager->set_connection_executors(connection_executors);
        }
        if (options.configure) {
            options.configure(*manager);
        }

        // SIGINT, SIGTERM and stop() start the same shutdown; the deadline stops the loop if the
        // handlers still running have not finished by then.
        detail::ShutdownDeadline deadline;
        auto strand = boost::asio::make_strand(io_ctx);
        detail::RunSignals signals(strand);
        const auto run =
            std::make_shared<HttpRun>(options, manager, loops, strand, signals.set(), deadline);
        signals.set().async_wait([run](const boost::system::error_code& ec, int) {
            if (ec == boost::asio::error::operation_aborted) {
                return;
            }
            begin_shutdown(run);
        });
        const auto control = run_control();
        auto registration = control->add([run] { begin_shutdown(run); }, executor.get());
        const detail::RunControl::BoundPort bound(*control, manager->port());

        boost::asio::co_spawn(run->strand, serve(run), boost::asio::detached);

        {
            LoopThreads threads(loops, registration, options.io_threads - 1);
            io_ctx.run();
            threads.join();
            ep = threads.failure();
        }
        deadline.finish();
        // A deadline that stopped the loops before the shutdown closed the manager leaves its port
        // bound and its connections open; closing is idempotent, and the handlers it posts run here.
        manager->close();
        for (auto* each : loops.all()) {
            each->restart();
            each->poll();
        }
        if (run->failure) {
            ep = run->failure;
        }
    }
    for (auto& own : own_loops) {
        detail::destroy_loop(std::move(own));
    }
    detail::destroy_loop(std::move(loop));

    if (ep) {
        std::rethrow_exception(ep);
    }
}

}  // namespace mcp
