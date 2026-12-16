/*
 * vforktest: POSIX vfork lends the address space instead of copying it
 * (docs/kernel/USER_ADDRESS_SPACE.md, "Lending the space: vfork").
 *
 * Each case leaves a value in g_shared from the child and reads it in the
 * parent: a copy (fork) would leave the parent's value untouched.
 *
 *   1. The child writes and _exits: the parent sees the write, and resumes
 *      only after it (the child ran first, on the same memory).
 *   2. The child writes and execs this program in its exit mode: the parent
 *      resumes at the exec, sees the write, and reaps the new image's status.
 *   3. An exec that fails leaves the child on the lent space: it reports
 *      the error there and _exits.
 *   4. With a second thread alive the space cannot be lent: vfork is a fork,
 *      and the child's write stays in its copy.
 *
 * The children call only _exit and execve, and never return from main, as
 * vfork requires: they share the parent's stack.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define EXEC_STATUS 5

static volatile int g_shared;
static char* const g_exec_argv[] = {"/bin/vforktest", "exit", 0};
static char* const g_missing_argv[] = {"/bin/vforktest-missing", 0};
static char* const g_empty_env[] = {0};

static int fail(const char* what, int got, int wanted) {
    printf("vforktest: %s: got %d, wanted %d\n", what, got, wanted);
    return 1;
}

static int reap(pid_t child, int wanted_status, const char* what) {
    int status = -1;
    if (waitpid(child, &status, 0) != child) {
        printf("vforktest: %s: waitpid failed\n", what);
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != wanted_status) {
        return fail(what, WEXITSTATUS(status), wanted_status);
    }
    return 0;
}

static int lent_then_exit(void) {
    g_shared = 0;
    pid_t child = vfork();
    if (child < 0) {
        printf("vforktest: vfork failed (errno %d)\n", errno);
        return 1;
    }
    if (child == 0) {
        g_shared = 1;
        _exit(7);
    }
    if (g_shared != 1) return fail("exit: the parent sees the child's write", g_shared, 1);
    return reap(child, 7, "exit");
}

static int lent_then_exec(void) {
    g_shared = 0;
    pid_t child = vfork();
    if (child < 0) return fail("exec: vfork", errno, 0);
    if (child == 0) {
        g_shared = 2;
        execve(g_exec_argv[0], g_exec_argv, g_empty_env);
        _exit(99);
    }
    if (g_shared != 2) return fail("exec: the parent sees the child's write", g_shared, 2);
    return reap(child, EXEC_STATUS, "exec");
}

static int lent_then_failed_exec(void) {
    g_shared = 0;
    pid_t child = vfork();
    if (child < 0) return fail("failed exec: vfork", errno, 0);
    if (child == 0) {
        execve(g_missing_argv[0], g_missing_argv, g_empty_env);
        g_shared = errno;
        _exit(3);
    }
    if (g_shared != ENOENT) return fail("failed exec: the child's errno", g_shared, ENOENT);
    return reap(child, 3, "failed exec");
}

static int g_release[2];

static void* parked(void* unused) {
    (void)unused;
    char byte;
    (void)read(g_release[0], &byte, 1);
    return 0;
}

static int copied_with_threads(void) {
    pthread_t thread;
    if (pipe(g_release) != 0 || pthread_create(&thread, 0, parked, 0) != 0) {
        puts("vforktest: threads: could not start the second thread");
        return 1;
    }
    g_shared = 0;
    pid_t child = vfork();
    if (child < 0) return fail("threads: vfork", errno, 0);
    if (child == 0) {
        g_shared = 9;
        _exit(4);
    }
    int result = reap(child, 4, "threads");
    if (!result && g_shared != 0) result = fail("threads: a copy keeps the parent's value", g_shared, 0);
    (void)write(g_release[1], "x", 1);
    pthread_join(thread, 0);
    return result;
}

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "exit") == 0) {
        return EXEC_STATUS;
    }
    if (lent_then_exit() || lent_then_exec() || lent_then_failed_exec() || copied_with_threads()) {
        return 1;
    }
    puts("vforktest: ok");
    return 0;
}
