#include "media/Process.h"
#include "base/Fd.h"
#include <sys/wait.h>
#include <sys/prctl.h>
#include <fcntl.h>
#include <cerrno>
#include <chrono>
#include <thread>
#include <stdexcept>

namespace sv {
void runProcess(const std::vector<std::string>& args, const std::string& log,
                unsigned timeoutSeconds, const volatile std::sig_atomic_t& stop) {
    if (args.empty() || args[0].empty() || args[0][0] != '/') throw std::runtime_error("absolute executable required");
    std::vector<char*> argv;
    for (const auto& argument : args) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
    Fd output(::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0640));
    Fd input(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    if (!output || !input) throw MediaError("process log/stdin open failed",true);
    const auto parent = ::getpid();
    const auto pid = ::fork();
    if (pid < 0) throw MediaError("fork failed",true);
    if (pid == 0) {
        if (::setpgid(0, 0) || ::prctl(PR_SET_PDEATHSIG, SIGKILL) || ::getppid() != parent) _exit(126);
        // The Worker handles SIGTERM itself; children must use default termination behavior.
        ::signal(SIGINT, SIG_DFL); ::signal(SIGTERM, SIG_DFL); ::signal(SIGPIPE, SIG_DFL);
        if (::dup2(input.get(), STDIN_FILENO) < 0 || ::dup2(output.get(), STDOUT_FILENO) < 0 ||
            ::dup2(output.get(), STDERR_FILENO) < 0) _exit(126);
        ::execv(argv[0], argv.data());
        _exit(127);
    }
    ::setpgid(pid, pid);
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(timeoutSeconds);
    bool terminating = false;
    auto killedAt = Clock::now();
    int status = 0;
    for (;;) {
        const auto result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid) break;
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) throw MediaError("waitpid failed",true);
        if (!terminating && (stop || Clock::now() >= deadline)) {
            ::kill(-pid, SIGTERM); terminating = true; killedAt = Clock::now();
        }
        if (terminating && Clock::now() - killedAt > std::chrono::seconds(2)) ::kill(-pid, SIGKILL);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (terminating || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw MediaError("media process failed/cancelled; log=" + log,
            terminating || WIFSIGNALED(status));
}
}
