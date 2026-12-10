#pragma once
#include <latch>

namespace meili::transport::testing_detail {
extern thread_local std::latch* receive_waiting;
}
