#include "core_runtime/ipc_channel.hpp"

#include <algorithm>
#include <exception>

int main() {
    try {
        auto endpoint = meili::runtime::IpcChannel::adopt(3);
        // Reverse each packet so an unchanged local echo cannot pass the test.
        while (auto message = endpoint.receive()) {
            std::reverse(message->begin(), message->end());
            if (!endpoint.send(*message)) return 1;
        }
        return 0;
    } catch (const std::exception&) {
        return 2;
    }
}
