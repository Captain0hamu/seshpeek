#include "bsess_tui_job.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

/* Self-exec fixtures contain only synthetic bytes. No shell, browser or network. */
#define DATA_LIMIT (4u * 1024u * 1024u)
#define ERROR_LIMIT (16u * 1024u)
static const char *self;
static unsigned cases;
static double case_deadline;
static pid_t owned[16];
static size_t owned_count;
static void disable_injection(void);
static void test_failure(const char *expression, int line);
#undef assert
#define assert(expression) ((expression) ? (void)0 : test_failure(#expression, __LINE__))

static double seconds(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void remember(pid_t pid)
{
    assert(pid > 0 && owned_count < sizeof owned / sizeof owned[0]);
    owned[owned_count++] = pid;
}

static void cleanup(void)
{
    disable_injection();
    /* Retain only unreaped children in this list; never signal a released PID. */
    for (size_t i = 0; i < owned_count; ++i) {
        int status;
        pid_t result = waitpid(owned[i], &status, WNOHANG);
        if (result == 0) {
            kill(owned[i], SIGKILL);
            while (waitpid(owned[i], NULL, 0) < 0 && errno == EINTR) {}
        }
    }
}

static void test_failure(const char *expression, int line)
{
    fprintf(stderr, "tui-job:%d: case %u: %s\n", line, cases, expression);
    cleanup();
    exit(1);
}

static void bounded(void)
{
    if (seconds() > case_deadline) {
        cleanup();
        fprintf(stderr, "tui-job case %u exceeded its deadline\n", cases);
        exit(1);
    }
}

static void begin(const char *name)
{
    cleanup();
    owned_count = 0;
    ++cases;
    case_deadline = seconds() + 4.0;
    printf("case %u: %s\n", cases, name);
    fflush(stdout);
}

#ifdef BS_TUI_JOB_WRAP
enum injection { NONE, PIPE, FCNTL, FORK, REALLOC, READ, WAIT };
static enum injection inject;
static unsigned nth, calls;
static int injected_errno;
static unsigned kill_calls, term_calls, kill9_calls;
static pid_t signal_target;
static void *tracked[2];
static size_t tracked_size[2];
static unsigned wipes, scratch_wipes;
static size_t previous_allocation;
static bool track_allocation_failure;
static void disable_injection(void) { inject = NONE; signal_target = 0; }
static bool hit(enum injection operation)
{
    if (inject != operation || ++calls != nth)
        return false;
    inject = NONE;
    errno = injected_errno;
    return true;
}
static void fail_on(enum injection operation, unsigned index, int error)
{
    inject = operation;
    nth = index;
    calls = 0;
    injected_errno = error;
}
int __real_pipe(int fds[2]);
int __wrap_pipe(int fds[2]) { return hit(PIPE) ? -1 : __real_pipe(fds); }
int __real_fcntl(int fd, int command, ...);
int __wrap_fcntl(int fd, int command, ...)
{
    int argument = 0;
    if (command == F_SETFD || command == F_SETFL) {
        va_list ap;
        va_start(ap, command);
        argument = va_arg(ap, int);
        va_end(ap);
    }
    if (hit(FCNTL))
        return -1;
    return __real_fcntl(fd, command, argument);
}
pid_t __real_fork(void);
pid_t __wrap_fork(void) { return hit(FORK) ? -1 : __real_fork(); }
void *__real_realloc(void *ptr, size_t size);
void *__wrap_realloc(void *ptr, size_t size)
{
    if (hit(REALLOC)) {
        if (track_allocation_failure) {
            assert(ptr && previous_allocation > 1);
            tracked[0] = ptr;
            tracked_size[0] = previous_allocation - 1;
        }
        return NULL;
    }
    previous_allocation = size;
    return __real_realloc(ptr, size);
}
ssize_t __real_read(int fd, void *buffer, size_t size);
ssize_t __wrap_read(int fd, void *buffer, size_t size)
{
    return hit(READ) ? -1 : __real_read(fd, buffer, size);
}
/* Nix's fortified sanitizer build lowers read to __read_chk. Preserve its
 * bounds checking rather than disabling fortification to enable injection. */
#ifdef __GLIBC__
ssize_t __real___read_chk(int fd, void *buffer, size_t size, size_t capacity);
ssize_t __wrap___read_chk(int fd, void *buffer, size_t size, size_t capacity)
{
    return hit(READ) ? -1 : __real___read_chk(fd, buffer, size, capacity);
}
#endif
pid_t __real_waitpid(pid_t pid, int *status, int options);
pid_t __wrap_waitpid(pid_t pid, int *status, int options)
{
    return hit(WAIT) ? -1 : __real_waitpid(pid, status, options);
}
int __real_kill(pid_t pid, int number);
int __wrap_kill(pid_t pid, int number)
{
    if (signal_target) {
        assert(pid == signal_target); /* No process groups, siblings or descendants. */
        ++kill_calls;
        term_calls += number == SIGTERM;
        kill9_calls += number == SIGKILL;
    }
    return __real_kill(pid, number);
}
void __real_OPENSSL_cleanse(void *ptr, size_t size);
void __wrap_OPENSSL_cleanse(void *ptr, size_t size)
{
    bool capture = false;
    for (size_t i = 0; i < 2; ++i) {
        if (tracked[i] && ptr == tracked[i]) {
            assert(size == tracked_size[i]);
            ++wipes;
            capture = true;
        }
    }
    if (!capture)
        ++scratch_wipes;
    __real_OPENSSL_cleanse(ptr, size);
    for (size_t i = 0; i < size; ++i)
        assert(((unsigned char *)ptr)[i] == 0);
}
static void track(const bs_tui_job *job)
{
    tracked[0] = job->data;
    tracked[1] = job->errors;
    tracked_size[0] = job->data_size;
    tracked_size[1] = job->error_size;
    wipes = 0;
}
static void untrack(void) { tracked[0] = tracked[1] = NULL; }
#else
static void disable_injection(void) {}
#endif

static unsigned char byte_at(size_t offset)
{
    return (unsigned char)((offset * 17u) % 251u); /* Includes embedded NULs. */
}
static void emit(int fd, size_t offset, size_t size)
{
    unsigned char bytes[4096];
    while (size) {
        size_t count = size < sizeof bytes ? size : sizeof bytes;
        for (size_t i = 0; i < count; ++i)
            bytes[i] = byte_at(offset + i);
        ssize_t n = write(fd, bytes, count);
        if (n < 0 && errno == EINTR)
            continue;
        assert(n > 0);
        offset += (size_t)n;
        size -= (size_t)n;
    }
}
static int fixture(const char *mode)
{
    alarm(6); /* Also bounds orphaned exec fixtures on assertion/CTest failure. */
    if (!strcmp(mode, "empty"))
        return 0;
    if (!strcmp(mode, "exact") || !strcmp(mode, "overflow")) {
        emit(1, 0, DATA_LIMIT + (!strcmp(mode, "overflow") ? 1u : 0u));
        return 0;
    }
    if (!strcmp(mode, "both")) {
        for (size_t i = 0; i < 256; ++i) {
            emit(1, i * 4096, 4096);
            emit(2, i * 4096, 4096);
        }
        return 23;
    }
    if (!strcmp(mode, "binary")) {
        emit(1, 0, 8193);
        emit(2, 0, 513);
        return 0;
    }
    if (!strcmp(mode, "eof")) {
        close(1);
        close(2);
        poll(NULL, 0, 250);
        return 0;
    }
    if (!strcmp(mode, "inherit")) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            alarm(3);
            poll(NULL, 0, 250);
            emit(1, 0, 17);
            _exit(0);
        }
        return 0;
    }
    if (!strcmp(mode, "tree")) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            alarm(3);
            close(1);
            close(2);
            for (;;) pause();
        }
        assert(write(1, &child, sizeof child) == sizeof child);
        for (;;) pause();
    }
    if (!strcmp(mode, "ignore"))
        assert(signal(SIGTERM, SIG_IGN) != SIG_ERR);
    emit(1, 0, 1); /* Readiness handshake after signal disposition. */
    for (;;) pause();
}

static pid_t start(bs_tui_job *job, const char *mode, long timeout)
{
    const char *message = NULL;
    char *args[] = {(char *)self, "--fixture", (char *)mode, NULL};
    assert(bs_tui_job_start(job, self, args, timeout, &message));
    assert(job->outcome == BS_TUI_JOB_RUNNING && job->pid > 0);
    assert(job->output >= 0 && job->diagnostic >= 0);
    assert(fcntl(job->output, F_GETFD) & FD_CLOEXEC);
    assert(fcntl(job->diagnostic, F_GETFL) & O_NONBLOCK);
    remember(job->pid);
    return job->pid;
}
static void pause_tick(void)
{
    bounded();
    poll(NULL, 0, 1);
}
static bs_tui_job_outcome finish(bs_tui_job *job)
{
    while (bs_tui_job_tick(job) == BS_TUI_JOB_RUNNING)
        pause_tick();
    assert(bs_tui_job_tick(job) == job->outcome);
    return job->outcome;
}
static void ready(bs_tui_job *job, size_t size)
{
    while (job->data_size < size) {
        assert(bs_tui_job_tick(job) == BS_TUI_JOB_RUNNING);
        pause_tick();
    }
}
static void released(pid_t pid)
{
    assert(waitpid(pid, NULL, WNOHANG) == -1 && errno == ECHILD);
    for (size_t i = 0; i < owned_count; ++i)
        if (owned[i] == pid)
            owned[i] = owned[--owned_count];
}
static void empty(const bs_tui_job *job, bs_tui_job_outcome outcome)
{
    assert(job->outcome == outcome && job->pid == -1);
    assert(job->output == -1 && job->diagnostic == -1);
    assert(!job->data && !job->errors && !job->data_size && !job->error_size);
}
static void bytes(const char *data, size_t size)
{
    assert(data);
    for (size_t i = 0; i < size; ++i)
        assert((unsigned char)data[i] == byte_at(i));
    assert(data[size] == 0);
}
static void reject_unchanged(bs_tui_job *job)
{
    unsigned char before[sizeof *job];
    memcpy(before, job, sizeof before);
    char *args[] = {(char *)self, "--fixture", "empty", NULL};
    const char *message = NULL;
    assert(!bs_tui_job_start(job, self, args, 1, &message));
    assert(message && *message && memcmp(before, job, sizeof before) == 0);
}
static int fd_count(void)
{
    int count = 0;
    for (int fd = 0; fd < 512; ++fd)
        if (fcntl(fd, F_GETFD) >= 0)
            ++count;
    return count;
}

static void lifecycle(void)
{
    bs_tui_job job;
    begin("init/reset/cancel idempotence and inactive ticks");
    bs_tui_job_init(&job);
    empty(&job, BS_TUI_JOB_IDLE);
    assert(bs_tui_job_tick(&job) == BS_TUI_JOB_IDLE);
    for (int i = 0; i < 2; ++i) {
        bs_tui_job_cancel(&job);
        empty(&job, BS_TUI_JOB_CANCELLED);
        reject_unchanged(&job);
        assert(bs_tui_job_tick(&job) == BS_TUI_JOB_CANCELLED);
        bs_tui_job_reset(&job);
        bs_tui_job_reset(&job);
        empty(&job, BS_TUI_JOB_IDLE);
    }

    const char *modes[] = {"exact", "overflow", "both", "binary"};
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
        begin(modes[i]);
        pid_t pid = start(&job, modes[i], 2000);
        bs_tui_job_outcome expected = i == 1 ? BS_TUI_JOB_CAPTURE_FAILED : BS_TUI_JOB_DONE;
        assert(finish(&job) == expected);
        released(pid);
        if (i == 1) {
            empty(&job, expected);
        } else {
            size_t data_size = i == 0 ? DATA_LIMIT : i == 2 ? 1024u * 1024u : 8193u;
            size_t error_size = i == 0 ? 0 : i == 2 ? ERROR_LIMIT : 513u;
            assert(job.data_size == data_size && job.error_size == error_size);
            bytes(job.data, data_size);
            if (error_size) bytes(job.errors, error_size);
            assert(WIFEXITED(job.status) && WEXITSTATUS(job.status) == (i == 2 ? 23 : 0));
#ifdef BS_TUI_JOB_WRAP
            track(&job);
#endif
        }
        reject_unchanged(&job);
        bs_tui_job_reset(&job);
#ifdef BS_TUI_JOB_WRAP
        if (i != 1) assert(wipes == (i == 0 ? 1u : 2u));
        untrack();
#endif
        empty(&job, BS_TUI_JOB_IDLE);
    }

    begin("start rejects running and retained DONE outcome without mutation; reuse");
    pid_t pid = start(&job, "sleep", 2000);
    ready(&job, 1);
    const char *message;
    char *args[] = {(char *)self, "--fixture", "empty", NULL};
    reject_unchanged(&job);
    bs_tui_job_reset(&job);
    released(pid);
    pid = start(&job, "binary", 2000);
    assert(finish(&job) == BS_TUI_JOB_DONE);
    released(pid);
    reject_unchanged(&job);
    bytes(job.data, job.data_size);
    bs_tui_job_reset(&job);

    begin("failed exec is DONE with status 127 and diagnostic, not startup success evidence");
    assert(bs_tui_job_start(&job, "/nonexistent-synthetic-tui-job-backend", args, 1000, &message));
    pid = job.pid;
    remember(pid);
    assert(finish(&job) == BS_TUI_JOB_DONE);
    assert(WIFEXITED(job.status) && WEXITSTATUS(job.status) == 127);
    assert(job.data_size == 0 && job.error_size > 0);
    assert(strstr(job.errors, "Cannot execute the CLI backend"));
    released(pid);
    bs_tui_job_reset(&job);
}

static void ordering_and_cancel(void)
{
    bs_tui_job job;
    bs_tui_job_init(&job);
    begin("EOF before reap remains RUNNING");
    pid_t pid = start(&job, "eof", 1000);
    while (job.output >= 0 || job.diagnostic >= 0) {
        assert(bs_tui_job_tick(&job) == BS_TUI_JOB_RUNNING);
        pause_tick();
    }
    assert(job.pid == pid && !job.exited);
    assert(finish(&job) == BS_TUI_JOB_DONE);
    released(pid);
    bs_tui_job_reset(&job);

    begin("reap before EOF remains RUNNING and drains descendant-held pipe");
    pid = start(&job, "inherit", 1000);
    while (job.pid > 0) {
        assert(bs_tui_job_tick(&job) == BS_TUI_JOB_RUNNING);
        pause_tick();
    }
    assert(job.exited && (job.output >= 0 || job.diagnostic >= 0));
    assert(finish(&job) == BS_TUI_JOB_DONE);
    assert(job.data_size == 17);
    bytes(job.data, 17);
    released(pid);
    bs_tui_job_reset(&job);

#ifdef __linux__
    /* The inherited-pipe fixture has exited, but may still be finishing _exit. */
    for (;;) {
        pid_t adopted = waitpid(-1, NULL, WNOHANG);
        if (adopted < 0) { assert(errno == ECHILD); break; }
        if (!adopted) pause_tick();
    }
#endif

    begin("real monotonic deadline includes one-second grace");
    double began = seconds();
    pid = start(&job, "sleep", 50);
    assert(finish(&job) == BS_TUI_JOB_TIMEOUT);
    double elapsed = seconds() - began;
    assert(elapsed >= 1.04 && elapsed < 2.5);
    empty(&job, BS_TUI_JOB_TIMEOUT);
    reject_unchanged(&job);
    released(pid);
    bs_tui_job_reset(&job);

    begin("ready child ignoring TERM is KILLed and captures cleansed");
    pid = start(&job, "ignore", 1000);
    ready(&job, 1);
#ifdef BS_TUI_JOB_WRAP
    track(&job);
    signal_target = pid;
    kill_calls = term_calls = kill9_calls = 0;
#endif
    began = seconds();
    bs_tui_job_cancel(&job);
    elapsed = seconds() - began;
    assert(elapsed >= 0.19 && elapsed < 1.0);
#ifdef BS_TUI_JOB_WRAP
    assert(term_calls == 1 && kill9_calls == 1 && kill_calls == 2 && wipes == 1);
    signal_target = 0;
    untrack();
#endif
    empty(&job, BS_TUI_JOB_CANCELLED);
    released(pid);
    bs_tui_job_reset(&job);
}

#ifdef BS_TUI_JOB_WRAP
static void injections(void)
{
    const enum injection operations[] = {PIPE, FCNTL, FORK};
    const unsigned counts[] = {2, 12, 1};
    for (size_t operation = 0; operation < 3; ++operation) {
        for (unsigned index = 1; index <= counts[operation]; ++index) {
            begin("partial-start syscall failure leaves no descriptors or children; retry works");
            bs_tui_job job;
            bs_tui_job_init(&job);
            unsigned char before[sizeof job];
            memcpy(before, &job, sizeof before);
            int descriptors = fd_count();
            fail_on(operations[operation], index, EMFILE);
            char *args[] = {(char *)self, "--fixture", "empty", NULL};
            const char *message = NULL;
            assert(!bs_tui_job_start(&job, self, args, 1000, &message));
            assert(inject == NONE && message && *message);
            assert(memcmp(before, &job, sizeof before) == 0);
            assert(fd_count() == descriptors);
            assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
            pid_t pid = start(&job, "empty", 1000);
            assert(finish(&job) == BS_TUI_JOB_DONE);
            released(pid);
            bs_tui_job_reset(&job);
            assert(fd_count() == descriptors);
        }
    }
    const enum injection failures[] = {REALLOC, READ, WAIT};
    for (size_t i = 0; i < 3; ++i) {
        begin(i == 0 ? "allocation failure after retained binary bytes wipes capture" :
              i == 1 ? "hard read failure cancels and wipes capture" : "reap failure abandons ownership, never signals");
        bs_tui_job job;
        bs_tui_job_init(&job);
        int descriptors = fd_count();
        pid_t pid = start(&job, "ignore", 1000);
        ready(&job, 1);
        track(&job);
        unsigned scratch_before = scratch_wipes;
        if (i == 0) {
            /* Fail the second capture growth, after retaining the first binary chunk. */
            bs_tui_job_reset(&job);
            released(pid);
            untrack();
            pid = start(&job, "binary", 1000);
            wipes = 0;
            track_allocation_failure = true;
        }
        signal_target = pid;
        kill_calls = 0;
        fail_on(failures[i], i == 0 ? 2u : 1u, i == 0 ? ENOMEM : i == 1 ? EIO : EINVAL);
        bs_tui_job_outcome expected = i == 2 ? BS_TUI_JOB_REAP_FAILED : BS_TUI_JOB_CAPTURE_FAILED;
        bs_tui_job_outcome result = finish(&job);
        if (result != expected || inject != NONE)
            fprintf(stderr, "injection %d: result %d expected %d, pending %d, calls %u\n",
                    (int)failures[i], (int)result, (int)expected, (int)inject, calls);
        assert(result == expected && inject == NONE);
        signal_target = 0;
        if (i == 2) {
            assert(kill_calls == 0);
            /* Injected non-ECHILD error does not actually reap: harness retains ownership. */
            assert(kill(pid, SIGKILL) == 0);
            while (waitpid(pid, NULL, 0) < 0) assert(errno == EINTR);
        }
        assert(wipes == 1);
        if (i == 0) assert(scratch_wipes > scratch_before);
        track_allocation_failure = false;
        untrack();
        empty(&job, expected);
        reject_unchanged(&job);
        released(pid);
        bs_tui_job_reset(&job);
        assert(fd_count() == descriptors);
    }
    const enum injection interruptions[] = {READ, WAIT};
    for (size_t i = 0; i < 2; ++i) {
        begin(i == 0 ? "read EINTR retries" : "waitpid EINTR preserves ownership and retries");
        bs_tui_job job;
        bs_tui_job_init(&job);
        pid_t pid = start(&job, "binary", 1000);
        fail_on(interruptions[i], 1, EINTR);
        assert(finish(&job) == BS_TUI_JOB_DONE && inject == NONE);
        assert(job.data_size == 8193 && job.error_size == 513);
        bytes(job.data, 8193);
        released(pid);
        bs_tui_job_reset(&job);
    }
    begin("cancel waitpid EINTR retries and reaps");
    bs_tui_job job;
    bs_tui_job_init(&job);
    pid_t pid = start(&job, "ignore", 1000);
    ready(&job, 1);
    fail_on(WAIT, 1, EINTR);
    bs_tui_job_cancel(&job);
    assert(inject == NONE);
    released(pid);

    for (unsigned index = 1; index <= 2; ++index) {
        begin(index == 1 ? "cancel preflight failure never signals uncertain PID" :
                           "cancel reap failure after TERM never escalates to KILL");
        bs_tui_job_init(&job);
        pid = start(&job, "ignore", 1000);
        ready(&job, 1);
        track(&job);
        signal_target = pid;
        kill_calls = term_calls = kill9_calls = 0;
        fail_on(WAIT, index, EIO);
        bs_tui_job_cancel(&job);
        assert(inject == NONE);
        assert(kill_calls == index - 1 && term_calls == index - 1 && kill9_calls == 0);
        assert(wipes == 1);
        signal_target = 0;
        untrack();
        empty(&job, BS_TUI_JOB_CANCELLED);
        /* Injected errors leave the child alive; the harness still owns it. */
        assert(kill(pid, SIGKILL) == 0);
        while (waitpid(pid, NULL, 0) < 0) assert(errno == EINTR);
        released(pid);
        bs_tui_job_reset(&job);
    }
}
#endif

static void external_reap(void)
{
    for (int cancel = 0; cancel < 2; ++cancel) {
        begin(cancel ? "external reap then cancel never signals released PID" :
                       "external reap ECHILD on tick never signals released PID");
        bs_tui_job job;
        bs_tui_job_init(&job);
        pid_t pid = start(&job, "empty", 1000);
        pid_t result;
        do {
            result = waitpid(pid, NULL, WNOHANG);
            if (!result) pause_tick();
        } while (!result || (result < 0 && errno == EINTR));
        assert(result == pid);
        released(pid);
#ifdef BS_TUI_JOB_WRAP
        signal_target = pid;
        kill_calls = 0;
#endif
        if (cancel) bs_tui_job_cancel(&job);
        else assert(finish(&job) == BS_TUI_JOB_REAP_FAILED);
#ifdef BS_TUI_JOB_WRAP
        assert(kill_calls == 0);
        signal_target = 0;
#endif
        empty(&job, cancel ? BS_TUI_JOB_CANCELLED : BS_TUI_JOB_REAP_FAILED);
        bs_tui_job_reset(&job);
    }
}

static void direct_only(void)
{
    begin("cancel signals only direct child, not sibling, process group or descendant");
    pid_t sibling = fork();
    assert(sibling >= 0);
    if (!sibling) {
        alarm(5);
        for (;;) pause();
    }
    remember(sibling);
    bs_tui_job job;
    bs_tui_job_init(&job);
    pid_t pid = start(&job, "tree", 1000);
    ready(&job, sizeof(pid_t));
    pid_t descendant;
    memcpy(&descendant, job.data, sizeof descendant);
    assert(descendant > 0 && descendant != sibling && descendant != pid);
#ifdef __linux__
    remember(descendant);
#endif
    assert(getpgid(pid) == getpgrp() && getpgid(sibling) == getpgrp());
#ifdef BS_TUI_JOB_WRAP
    signal_target = pid;
#endif
    bs_tui_job_cancel(&job);
#ifdef BS_TUI_JOB_WRAP
    signal_target = 0;
#endif
    released(pid);
    assert(kill(sibling, 0) == 0 && kill(descendant, 0) == 0);
#ifdef __linux__
    assert(waitpid(descendant, NULL, WNOHANG) == 0);
#endif
    assert(waitpid(sibling, NULL, WNOHANG) == 0);
    assert(kill(sibling, SIGKILL) == 0);
    while (waitpid(sibling, NULL, 0) < 0) assert(errno == EINTR);
    released(sibling);
    assert(kill(descendant, SIGKILL) == 0);
#ifdef __linux__
    /* Subreaper keeps fixture grandchildren collectable instead of leaving zombies. */
    while (waitpid(descendant, NULL, 0) < 0) assert(errno == EINTR);
    released(descendant);
#endif
    bs_tui_job_reset(&job);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--fixture"))
        return fixture(argv[2]);
    self = argv[0];
    assert(atexit(cleanup) == 0);
    alarm(28);
#ifdef __linux__
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
#endif
    int descriptors = fd_count();
    lifecycle();
    ordering_and_cancel();
    direct_only();
#ifdef BS_TUI_JOB_WRAP
    injections();
#endif
    external_reap();
    cleanup();
    assert(fd_count() == descriptors);
    /* Reap the short-lived inherited-pipe fixture, adopted on Linux. */
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    printf("tui-job: %u cases passed%s\n", cases,
#ifdef BS_TUI_JOB_WRAP
           " (Linux syscall/cleanse wrappers)"
#else
           " (portable lifecycle coverage; syscall injection unavailable)"
#endif
    );
    return 0;
}
