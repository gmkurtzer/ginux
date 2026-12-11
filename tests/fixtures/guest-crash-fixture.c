/* Reproducer for proposed Gate 56: a managed process that faults or aborts
 * must terminate only itself, never the Ginux instance.
 *
 * Build statically and run inside an instance:
 *
 *   cc -static -O2 -pthread tests/fixtures/guest-crash-fixture.c -o guest-crash
 *
 * Modes:
 *   guest-crash               fault in a single thread
 *   guest-crash threads       park 4 worker threads in blocking syscalls first,
 *                             so the fault kills a group whose other threads
 *                             are stopped mid-syscall
 *   guest-crash race          keep 8 threads looping through Ginux-mediated
 *                             file syscalls, so some are likely stopped in the
 *                             supervisor when the process dies
 *   guest-crash abort [MODE]  die through abort() (SIGABRT, like a failed
 *                             glibc assertion) instead of SIGSEGV
 *
 * Expected result: the process dies with SIGSEGV or SIGABRT and the instance
 * keeps running. On the reported `selective` Rocky instance, repeated `race`
 * runs terminated the instance. The `race` mode is timing dependent; it
 * preserves the observed reproducer and is not itself the bounded
 * deterministic regression the gate requires. */
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void *worker(void *arg) {
    (void)arg;
    for (;;)
        sleep(1);
    return NULL;
}

static void *racer(void *arg) {
    char buffer[256];
    (void)arg;
    for (;;) {
        int fd = open("/etc/os-release", O_RDONLY);
        if (fd >= 0) {
            if (read(fd, buffer, sizeof buffer) < 0)
                buffer[0] = 0;
            close(fd);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    int use_abort = argc > 1 && strcmp(argv[1], "abort") == 0;
    const char *mode = argc > 1 + use_abort ? argv[1 + use_abort] : "";
    if (strcmp(mode, "threads") == 0) {
        pthread_t thread;
        for (int i = 0; i < 4; i++)
            pthread_create(&thread, NULL, worker, NULL);
        usleep(200000);
    } else if (strcmp(mode, "race") == 0) {
        pthread_t thread;
        for (int i = 0; i < 8; i++)
            pthread_create(&thread, NULL, racer, NULL);
        usleep(50000);
    }
    printf("guest-crash: %s now (pid %d)\n", use_abort ? "aborting" : "faulting", getpid());
    fflush(stdout);
    if (use_abort)
        assert(getpid() == 0);
    *(volatile int *)0 = 1;
    return 0;
}
