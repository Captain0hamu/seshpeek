#include "bsess.h"
#include "bsess_process.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            fprintf(stderr, "process adapter check failed at line %d: %s\n", __LINE__,             \
                    #expression);                                                                  \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int check_pipe(bool nonblocking)
{
    int fds[2];
    CHECK(bs_process_pipe(fds, nonblocking) == 0);
    for (int i = 0; i < 2; i++) {
        CHECK(fcntl(fds[i], F_GETFD) & FD_CLOEXEC);
        CHECK(!!(fcntl(fds[i], F_GETFL) & O_NONBLOCK) == nonblocking);
        CHECK(close(fds[i]) == 0);
    }
    return 0;
}

int main(void)
{
    CHECK(check_pipe(false) == 0);
    CHECK(check_pipe(true) == 0);
    unsigned char random[257];
    CHECK(bs_process_random_bytes(random, sizeof random));
    CHECK(bs_process_random_bytes(NULL, 0));
    unsigned long long self = bs_process_start(getpid(), NULL);
    CHECK(self != 0);
    CHECK(bs_process_matches(getpid(), self, false));
    CHECK(!bs_process_matches(getpid(), self + 1, false));
    CHECK(bs_process_signal_verified(getpid(), self + 1, false, SIGKILL) ==
          BS_PROCESS_SIGNAL_UNVERIFIED);
    CHECK(bs_process_enable_subreaper() == 0);

    int pipefd[2];
    CHECK(bs_process_pipe(pipefd, false) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pipefd[0]);
        if (setsid() < 0 || write(pipefd[1], "x", 1) != 1)
            _exit(99);
        for (;;)
            pause();
    }
    close(pipefd[1]);
    char ready;
    CHECK(read(pipefd[0], &ready, 1) == 1);
    close(pipefd[0]);
    unsigned long long start = bs_process_start(child, NULL);
    CHECK(start && bs_process_matches(child, start, true));
    CHECK(bs_process_signal_verified(child, start + 1, true, SIGKILL) ==
          BS_PROCESS_SIGNAL_UNVERIFIED);
    CHECK(bs_process_matches(child, start, true));
    CHECK(bs_process_signal_verified(child, start, true, SIGTERM) == BS_PROCESS_SIGNAL_SENT);
    siginfo_t status = {0};
    CHECK(waitid(P_PID, (id_t)child, &status, WEXITED | WNOWAIT) == 0);
    CHECK(status.si_code == CLD_KILLED && status.si_status == SIGTERM);
    CHECK(bs_process_start(child, NULL) == 0);
    CHECK(!bs_process_matches(child, start, true));
    CHECK(waitpid(child, NULL, 0) == child);

    CHECK(bs_process_pipe(pipefd, false) == 0);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pipefd[0]);
        pid_t descendant = fork();
        if (descendant < 0)
            _exit(98);
        if (!descendant) {
            if (setsid() < 0 || write(pipefd[1], "x", 1) != 1)
                _exit(97);
            for (;;)
                pause();
        }
        _exit(0);
    }
    close(pipefd[1]);
    CHECK(read(pipefd[0], &ready, 1) == 1);
    close(pipefd[0]);
    CHECK(waitpid(child, NULL, 0) == child);
    bs_process_reap_owned_descendants();
    errno = 0;
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    puts("process adapter: pipes/random/identity/pidfd/zombies/subreaper cleanup PASS");
    return 0;
}
