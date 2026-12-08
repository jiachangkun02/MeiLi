#pragma once

#include "core_runtime/event_loop.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <source_location>
#include <string_view>

namespace event_loop_tests {

using meili::runtime::EventLoop;
using meili::runtime::PostResult;

template <class Future>
void await(Future& future, std::string_view diagnostic,
           std::source_location caller = std::source_location::current()) {
    if (future.wait_for(std::chrono::seconds{2}) == std::future_status::ready) return;
    // A stuck runner can block forever during stack unwinding. CTest isolates each case.
    ADD_FAILURE_AT(caller.file_name(), static_cast<int>(caller.line())) << diagnostic;
    std::fflush(nullptr);
    std::_Exit(EXIT_FAILURE);
}

class Signal {
public:
    void set() { sender_.set_value(); }
    void wait(std::string_view diagnostic,
              std::source_location caller = std::source_location::current()) {
        await(receiver_, diagnostic, caller);
    }

private:
    std::promise<void> sender_;
    std::shared_future<void> receiver_ = sender_.get_future().share();
};

}  // namespace event_loop_tests
