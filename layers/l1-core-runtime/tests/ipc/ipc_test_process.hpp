#pragma once

#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <system_error>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace ipc_test {

// Runs the same echo peer for the IPC suite and the cross-module test.
// Each caller closes its local copy of the peer endpoint after spawning.
class Child {
public:
    explicit Child(int endpoint) {
        posix_spawn_file_actions_t actions;
        int error = posix_spawn_file_actions_init(&actions);
        if (error) throw std::system_error(error, std::generic_category(), "initialize spawn actions");
        error = posix_spawn_file_actions_adddup2(&actions, endpoint, 3);
        char program[] = MEILI_IPC_TEST_PEER;
        char* args[] = {program, nullptr};
        if (!error) error = posix_spawn(&pid_, program, &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        if (error) throw std::system_error(error, std::generic_category(), "spawn IPC test peer");
    }

    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    ~Child() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL); // A premature test exit may leave the peer blocked in receive().
            int status;
            while (::waitpid(pid_, &status, 0) == -1 && errno == EINTR) {}
        }
    }

    int wait() {
        int status;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status, 0);
        } while (result == -1 && errno == EINTR);
        if (result == -1) {
            const int error = errno;
            if (error == ECHILD) pid_ = -1;
            throw std::system_error(error, std::generic_category(), "wait for IPC test peer");
        }
        pid_ = -1;
        return status;
    }

private:
    pid_t pid_ = -1;
};

} // namespace ipc_test
