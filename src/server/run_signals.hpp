#pragma once

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/signal_set.hpp>

#include <optional>

namespace mcp::detail {

/**
 * @brief The SIGINT and SIGTERM handling of one run_stdio() or run_http() call.
 *
 * @details Boost.Asio replaces the disposition of a signal when the first signal_set in the process
 * adds it, and sets SIG_DFL when the last one removes it. When the last run in progress ends, the
 * dispositions the runs replaced are put back, and one the program installed while they ran stays.
 * A program that changes these dispositions on another thread while a run starts or ends races
 * with it.
 */
class RunSignals {
   public:
    explicit RunSignals(const boost::asio::any_io_executor& executor);
    ~RunSignals();
    RunSignals(const RunSignals&) = delete;
    RunSignals& operator=(const RunSignals&) = delete;
    RunSignals(RunSignals&&) = delete;
    RunSignals& operator=(RunSignals&&) = delete;

    /// The set that receives SIGINT and SIGTERM until this is destroyed.
    [[nodiscard]] boost::asio::signal_set& set() { return *set_; }

   private:
    std::optional<boost::asio::signal_set> set_;
};

}  // namespace mcp::detail
