#include "run_signals.hpp"

#include <array>
#include <csignal>
#include <cstddef>
#include <mutex>

namespace mcp::detail {

namespace {

#ifdef BOOST_ASIO_HAS_SIGACTION

using Disposition = struct sigaction;

Disposition disposition_of(int number) {
    Disposition disposition{};
    ::sigaction(number, nullptr, &disposition);
    return disposition;
}

void install(int number, const Disposition& disposition) { ::sigaction(number, &disposition, nullptr); }

bool takes_siginfo(const Disposition& disposition) {
    return (static_cast<unsigned int>(disposition.sa_flags) & static_cast<unsigned int>(SA_SIGINFO)) !=
           0U;
}

bool same(const Disposition& left, const Disposition& right) {
    const bool siginfo = takes_siginfo(left);
    if (siginfo != takes_siginfo(right)) {
        return false;
    }
    return siginfo ? left.sa_sigaction == right.sa_sigaction : left.sa_handler == right.sa_handler;
}

#else

// Asio installs its handler with signal(), which cannot read a disposition without replacing it: a
// signal that arrives while SIG_IGN stands in is ignored.
using Disposition = void (*)(int);

Disposition disposition_of(int number) {
    const Disposition disposition = std::signal(number, SIG_IGN);
    std::signal(number, disposition);
    return disposition;
}

void install(int number, Disposition disposition) { std::signal(number, disposition); }

bool same(Disposition left, Disposition right) { return left == right; }

#endif

/// What the runs in progress share; guarded by `mutex`.
struct SharedSignals {
    static constexpr std::array<int, 2> numbers{SIGINT, SIGTERM};

    std::mutex mutex;
    std::size_t runs{0};
    /// The dispositions the first of the runs in progress replaced, and Asio's that replaced them;
    /// the two are the same when another signal_set already held the signal.
    std::array<Disposition, numbers.size()> replaced{};
    std::array<Disposition, numbers.size()> installed{};
};

SharedSignals& shared_signals() {
    // Never destroyed: a run may end while the process exits.
    static auto* s_shared = new SharedSignals();
    return *s_shared;
}

}  // namespace

RunSignals::RunSignals(const boost::asio::any_io_executor& executor) : set_(std::in_place, executor) {
    auto& shared = shared_signals();
    const std::scoped_lock lock(shared.mutex);
    const bool first = shared.runs == 0;
    for (std::size_t i = 0; i < SharedSignals::numbers.size(); ++i) {
        const int number = SharedSignals::numbers[i];
        if (first) {
            shared.replaced[i] = disposition_of(number);
        }
        set_->add(number);
        if (first) {
            shared.installed[i] = disposition_of(number);
        }
    }
    ++shared.runs;
}

RunSignals::~RunSignals() {
    auto& shared = shared_signals();
    const std::scoped_lock lock(shared.mutex);
    if (--shared.runs != 0) {
        set_.reset();
        return;
    }
    std::array<Disposition, SharedSignals::numbers.size()> before{};
    for (std::size_t i = 0; i < before.size(); ++i) {
        before[i] = disposition_of(SharedSignals::numbers[i]);
    }
    // A signal that arrives between this reset and the install below takes the default action.
    set_.reset();
    for (std::size_t i = 0; i < before.size(); ++i) {
        const int number = SharedSignals::numbers[i];
        if (same(disposition_of(number), before[i])) {
            // Asio keeps its handler while another signal_set in the process holds the signal.
            continue;
        }
        if (!same(before[i], shared.installed[i])) {
            // The program replaced Asio's handler while the runs went on.
            install(number, before[i]);
        } else if (!same(shared.replaced[i], shared.installed[i])) {
            install(number, shared.replaced[i]);
        }
    }
}

}  // namespace mcp::detail
