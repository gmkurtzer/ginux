/* Freestanding x86-64 workload installed as /usr/bin/bash for `ginux native`
 * supervision checks. `native` always runs bash with fixed arguments, so the
 * scenario is read from /scenario in the instance root. */
typedef unsigned long word;

void *memset(void *destination, int value, word length)
{
    unsigned char *bytes = destination;
    for (word at = 0; at < length; ++at) bytes[at] = (unsigned char)value;
    return destination;
}

#ifdef CLONE_SNAPSHOT_COLLISION
__attribute__((used, section(".ginux_clone_collision")))
static const char occupied_snapshot_page[4096] = {0x5a};
#endif

static long call3(long number, word a, word b, word c)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return result;
}

static long call4(long number, word a, word b, word c, word d)
{
    long result;
    register word r10 __asm__("r10") = d;
    __asm__ volatile("syscall" : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10)
                     : "rcx", "r11", "memory");
    return result;
}

static long call5(long number, word a, word b, word c, word d, word e)
{
    long result;
    register word r10 __asm__("r10") = d;
    register word r8 __asm__("r8") = e;
    __asm__ volatile("syscall" : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return result;
}

static long call6(long number, word a, word b, word c, word d, word e, word f)
{
    long result;
    register word r10 __asm__("r10") = d;
    register word r8 __asm__("r8") = e;
    register word r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return result;
}

static void print(const char *value)
{
    word count = 0;
    while (value[count]) ++count;
    call3(1, 1, (word)value, count);
}

/* One write per line: supervisor audit lines share stdout. */
static void print_result(const char *label, long value)
{
    char line[96];
    char digits[24];
    word length = 0, at = sizeof digits;
    word magnitude = value < 0 ? -(word)value : (word)value;
    do digits[--at] = '0' + magnitude % 10; while (magnitude /= 10);
    if (value < 0) digits[--at] = '-';
    while (*label && length < sizeof line - 26) line[length++] = *label++;
    while (at < sizeof digits) line[length++] = digits[at++];
    line[length++] = '\n';
    call3(1, 1, (word)line, length);
}

/* The supervisor answers TIOCGPGRP itself on a descriptor it tracks as the
 * console; any other descriptor gets the host's answer (ENOTTY or EBADF). */
static long tracked_as_console(long fd)
{
    int group = 0;
    return call3(16, fd, 0x540f /* TIOCGPGRP */, (word)&group) == 0;
}

/* Run one call in a child, which owns a copy of the descriptor table, and
 * report whether 240 is still the instance /dev/null and 241 the console,
 * neither one close-on-exec. With probe labels the child also reports
 * F_GETFD of the workload's descriptors 239, 242, 250, 300 and 301 after
 * the call, and whether 250, a console copy, is still tracked as one. */
static void protected_step(const char *label, const char *intact, const char *const *probes,
                           long number, word a, word b, word c)
{
    static const long probed[5] = {239, 242, 250, 300, 301};
    int status = 0;
    long pid = call3(57, 0, 0, 0);
    if (pid == 0) {
        print_result(label, call3(number, a, b, c));
        for (int at = 0; probes && at < 5; ++at)
            print_result(probes[at], call3(72, probed[at], 1 /* F_GETFD */, 0));
        if (probes) print_result(probes[5], tracked_as_console(250));
        call3(231, call3(72, 240, 1, 0) == 0 && call3(72, 241, 1, 0) == 0
                   && call3(1, 240, (word)"P\n", 2) == 2 && call3(1, 241, (word)"P\n", 2) == 2
                   && tracked_as_console(241), 0, 0);
    }
    print_result(intact, pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid
                         && status == 256);
}

static volatile long yield_signals;

static void yield_signal_handler(int signal)
{
    (void)signal;
    ++yield_signals;
}

static int sigchld_pipe = -1;
static volatile int sigchld_seen;

static void sigchld_handler(int signal)
{
    (void)signal;
    sigchld_seen = 1;
    call3(1, sigchld_pipe, (word)"c", 1);
}

/* Wait in userspace, with no syscall, until *cell leaves its initial value.
 * The bound is a few seconds, so a broken supervisor fails the check. */
static void wait_for_cell(volatile long *cell, long initial)
{
    for (long spins = 0; *cell == initial && spins < 100000000; ++spins)
        __asm__ volatile("pause");
}

/* Wait until the kernel has cleared a CLONE_CHILD_CLEARTID cell: the thread is
 * then gone, and nothing of it is left to be caught in a stop at exit. */
static void join_thread(volatile int *ctid)
{
    for (long spins = 0; *ctid != 0 && spins < 100000000; ++spins)
        __asm__ volatile("pause");
}

static volatile long thread_sigchld_tid;

static void thread_sigchld_handler(int signal)
{
    (void)signal;
    thread_sigchld_tid = call3(186, 0, 0, 0);
}

static volatile int restart_signals;

void sigchld_restorer(void);

static void restart_handler(int signal)
{
    (void)signal;
    ++restart_signals;
}

/* Run NUMBER while CHILDREN children exit, 50 ms and 300 ms into it. Under
 * ptrace a child's SIGCHLD, ignored by default, still interrupts the call; a
 * timed poll, relative clock_nanosleep or timed futex wait then returns
 * ERESTART_RESTARTBLOCK and Linux continues it as restart_syscall. */
static long while_children_exit(int children, long number, word a, word b, word c, word d)
{
    static const word delays[2][2] = {{0, 50000000}, {0, 300000000}};
    long pids[2] = {0, 0};
    int status = 0;
    for (int at = 0; at < children; ++at) {
        pids[at] = call3(57, 0, 0, 0);
        if (pids[at] == 0) {
            call4(230, 1 /* CLOCK_MONOTONIC */, 0, (word)delays[at], 0);
            call3(231, 0, 0, 0);
        }
    }
    long result = call4(number, a, b, c, d);
    for (int at = 0; at < children; ++at) call4(61, pids[at], (word)&status, 0, 0);
    return result;
}

/* What a SIGUSR1 handler saw in its ucontext: count, rip, rax, rdi, rsi.
 * scripts/test-native-replay-signal.py reads it from the fixture's memory. */
static volatile word replay_signal_context[5];

static void replay_signal_handler(int signal, void *info, void *context)
{
    /* x86-64 ucontext: uc_flags, uc_link, uc_stack (24 bytes), then
     * sigcontext r8..r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip. */
    const word *registers = (const word *)((const char *)context + 40);
    (void)signal;
    (void)info;
    replay_signal_context[1] = registers[16];
    replay_signal_context[2] = registers[13];
    replay_signal_context[3] = registers[8];
    replay_signal_context[4] = registers[9];
    ++replay_signal_context[0];
}

static void print_replay_signal(word caller_rdi, word caller_rsi)
{
    print_result("GINUX_FIXTURE: replay-signal-handled=", replay_signal_context[0]);
    print_result("GINUX_FIXTURE: replay-signal-handler-args-match=",
                 replay_signal_context[0] == 0
                     || (replay_signal_context[3] == caller_rdi
                         && replay_signal_context[4] == caller_rsi));
}

static long replay_signal_blocking_send(int restart)
{
    struct address { unsigned short family, port; unsigned address; char zero[8]; };
    struct address loopback = {2, restart ? 0xa446 : 0xa346,
                               0x0100007f, {0}}; /* 18083 or 18084 */
    static char fill[4096], payload = 'r', drained[65536];
    int send_buffer = 1024, status = 0;
    struct { word seconds, nanoseconds; } pause = {0, 50000000};
    struct { word handler, flags, restorer, mask; } action = {
        (word)replay_signal_handler,
        0x04000004 | (restart ? 0x10000000 : 0) /* SA_RESTORER | SA_SIGINFO | SA_RESTART */,
        (word)sigchld_restorer, 0};
    long listener = call3(41, 2, 1 /* SOCK_STREAM */, 0);
    long sender = call3(41, 2, 1, 0);
    if (listener < 0 || sender < 0
        || call5(54, sender, 1 /* SOL_SOCKET */, 7 /* SO_SNDBUF */,
                 (word)&send_buffer, sizeof send_buffer) < 0
        || call5(54, listener, 1 /* SOL_SOCKET */, 8 /* SO_RCVBUF */,
                 (word)&send_buffer, sizeof send_buffer) < 0
        || call3(49, listener, (word)&loopback, sizeof loopback) < 0
        || call3(50, listener, 1, 0) < 0
        || call3(42, sender, (word)&loopback, sizeof loopback) < 0)
        return -100;
    long receiver = call3(43, listener, 0, 0);
    if (receiver < 0 || call3(72, sender, 4 /* F_SETFL */, 0x800 /* O_NONBLOCK */) < 0)
        return -101;
    long filled = 0;
    for (int attempt = 0; attempt < 1024; ++attempt) {
        long sent = call6(44, sender, (word)fill, sizeof fill, 0, 0, 0);
        if (sent == -11) break;
        if (sent <= 0) return -102;
        filled += sent;
    }
    if (filled == 0 || call3(72, sender, 4 /* F_SETFL */, 0) < 0
        || call4(13, 10, (word)&action, 0, 8) != 0)
        return -103;
    long child = call3(57, 0, 0, 0);
    if (child == 0) {
        call3(72, receiver, 4 /* F_SETFL */, 0x800 /* O_NONBLOCK */);
        for (int round = 0; round < 10; ++round) {
            call3(35, (word)&pause, 0, 0);
            while (call6(45, receiver, (word)drained, sizeof drained, 0, 0, 0) > 0) {}
        }
        call3(231, 0, 0, 0);
    }
    if (child < 0) return -104;
    print_result("GINUX_FIXTURE: replay-signal-ready=", 1);
    long result = call6(44, sender, (word)&payload, 1, 0, 0, 0);
    call4(61, child, (word)&status, 0, 0);
    print_result("GINUX_FIXTURE: replay-signal-blocking-send=", result);
    print_replay_signal(sender, (word)&payload);
    return result;
}

static volatile int close_range_signals;
static volatile long close_range_handler_250 = 1, close_range_handler_fd = -1;

/* A handler for a signal sent during a close_range runs after the whole
 * call: the workload's 250 is already closed, and a descriptor it opens
 * stays open. */
static void close_range_handler(int signal)
{
    (void)signal;
    ++close_range_signals;
    close_range_handler_250 = call3(72, 250, 1 /* F_GETFD */, 0);
    close_range_handler_fd = call3(2, (word)"/scenario", 0, 0);
}

void sigchld_restorer(void);
__asm__(".global sigchld_restorer\n"
        "sigchld_restorer:\n"
        "mov $15, %rax\n"
        "syscall\n");

long native_thread_trap(word flags, word stack);
__asm__(".global native_thread_trap\n"
        "native_thread_trap:\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "int3\n"
        "ud2\n"
        "1: ret\n");

long native_clone_spawn(void *args, word size);
__asm__(".global native_clone_spawn\n"
        "native_clone_spawn:\n"
        "mov $435, %rax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "mov $7, %edi\n"
        "mov $231, %eax\n"
        "syscall\n"
        "ud2\n"
        "1: ret\n");

/* A CLONE_THREAD child that stores the result of syscall `number` with
 * arguments a and b in *result and exits. */
long native_thread_call(word flags, word stack, word number, word a, word b,
                        volatile long *result);
__asm__(".global native_thread_call\n"
        "native_thread_call:\n"
        "push %r12\n"
        "push %r13\n"
        "push %r14\n"
        "push %r15\n"
        "mov %rdx, %r12\n"
        "mov %rcx, %r13\n"
        "mov %r8, %r14\n"
        "mov %r9, %r15\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "mov %r12, %rax\n"
        "mov %r13, %rdi\n"
        "mov %r14, %rsi\n"
        "xor %edx, %edx\n"
        "syscall\n"
        "mov %rax, (%r15)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "1: pop %r15\n"
        "pop %r14\n"
        "pop %r13\n"
        "pop %r12\n"
        "ret\n");

/* A CLONE_THREAD child that stores the result of wait4(pid, status, 0, 0) in
 * *result and exits. Unlike native_thread_call it takes the child tid cell
 * that CLONE_CHILD_CLEARTID needs. */
long native_thread_wait4(word flags, word stack, word pid, volatile int *status,
                         volatile long *result, volatile int *ctid);
__asm__(".global native_thread_wait4\n"
        "native_thread_wait4:\n"
        "push %r12\n"
        "push %r13\n"
        "push %r14\n"
        "mov %rdx, %r12\n"
        "mov %rcx, %r13\n"
        "mov %r8, %r14\n"
        "mov %r9, %r10\n"
        "xor %edx, %edx\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "mov $61, %eax\n"
        "mov %r12, %rdi\n"
        "mov %r13, %rsi\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "syscall\n"
        "mov %rax, (%r14)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "1: pop %r14\n"
        "pop %r13\n"
        "pop %r12\n"
        "ret\n");

/* A CLONE_THREAD child that forks, stores the new process's id in *result and
 * exits. The forked process exits with status 7. */
long native_thread_fork(word flags, word stack, volatile long *result, volatile int *ctid);
__asm__(".global native_thread_fork\n"
        "native_thread_fork:\n"
        "push %r12\n"
        "mov %rdx, %r12\n"
        "mov %rcx, %r10\n"
        "xor %edx, %edx\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 2f\n"
        "mov $17, %edi\n"
        "xor %esi, %esi\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "mov $7, %edi\n"
        "mov $231, %eax\n"
        "syscall\n"
        "ud2\n"
        "1: mov %rax, (%r12)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "2: pop %r12\n"
        "ret\n");

/* A CLONE_THREAD child that stores its tid in *tid, then spins in userspace
 * until *stop is nonzero and exits. */
long native_thread_idle(word flags, word stack, volatile long *tid, volatile long *stop,
                        volatile int *ctid);
__asm__(".global native_thread_idle\n"
        "native_thread_idle:\n"
        "push %r12\n"
        "push %r13\n"
        "mov %rdx, %r12\n"
        "mov %rcx, %r13\n"
        "mov %r8, %r10\n"
        "xor %edx, %edx\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 2f\n"
        "mov $186, %eax\n"
        "syscall\n"
        "mov %rax, (%r12)\n"
        "1: pause\n"
        "cmpq $0, (%r13)\n"
        "je 1b\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "2: pop %r13\n"
        "pop %r12\n"
        "ret\n");

/* A CLONE_THREAD child that sets *ran to 1 and exits, with the tid cells and
 * TLS pointer given to clone. */
long native_thread_flag(word flags, word stack, word ptid, word ctid, word tls,
                        volatile long *ran);
__asm__(".global native_thread_flag\n"
        "native_thread_flag:\n"
        "push %r12\n"
        "mov %r9, %r12\n"
        "mov %rcx, %r10\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "movq $1, (%r12)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "1: pop %r12\n"
        "ret\n");

static volatile long descriptor_mutation_start;
static volatile long descriptor_mutation_entered;
static volatile long descriptor_mutation_result = -1000;
static volatile long descriptor_sibling_start;
static volatile long descriptor_sibling_entered;
static volatile long descriptor_sibling_result = -1000;

/* Two CLONE_FILES threads used to force a descriptor-table interleaving. The
 * first blocks in F_SETLKW while the host test owns the conflicting lock. The
 * second attempts dup only after the first entered its syscall. */
long native_gated_fcntl(word flags, word stack, const void *lock);
__asm__(".global native_gated_fcntl\n"
        "native_gated_fcntl:\n"
        "push %r12\n"
        "mov %rdx, %r12\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 2f\n"
        "1: cmpl $0, descriptor_mutation_start(%rip)\n"
        "je 1b\n"
        "movq $1, descriptor_mutation_entered(%rip)\n"
        "mov $72, %eax\n"
        "mov $1, %edi\n"
        "mov $7, %esi\n"
        "mov %r12, %rdx\n"
        "syscall\n"
        "mov %rax, descriptor_mutation_result(%rip)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "2: pop %r12\n"
        "ret\n");

long native_gated_dup(word flags, word stack, word source);
__asm__(".global native_gated_dup\n"
        "native_gated_dup:\n"
        "push %r12\n"
        "mov %rdx, %r12\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 2f\n"
        "1: cmpl $0, descriptor_sibling_start(%rip)\n"
        "je 1b\n"
        "movq $1, descriptor_sibling_entered(%rip)\n"
        "mov $32, %eax\n"
        "mov %r12, %rdi\n"
        "syscall\n"
        "mov %rax, descriptor_sibling_result(%rip)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "2: pop %r12\n"
        "ret\n");

static volatile long descriptor_gap_ready;
static volatile long descriptor_gap_result = -1000;

/* A CLONE_FILES thread that sets descriptor_gap_ready once it runs, past
 * its first trace stop, then calls dup2(source, target) once the byte at
 * *gate, a shared mapping of a file the host test writes, is set. It makes
 * no system call in between, so its dup2 is its next trace stop. */
long native_gap_dup2(word flags, word stack, const volatile char *gate, word source,
                     word target);
__asm__(".global native_gap_dup2\n"
        "native_gap_dup2:\n"
        "push %r12\n"
        "push %r13\n"
        "push %r14\n"
        "mov %rdx, %r12\n"
        "mov %rcx, %r13\n"
        "mov %r8, %r14\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 2f\n"
        "movq $1, descriptor_gap_ready(%rip)\n"
        "1: pause\n"
        "cmpb $0, (%r12)\n"
        "je 1b\n"
        "mov $33, %eax\n"
        "mov %r13, %rdi\n"
        "mov %r14, %rsi\n"
        "syscall\n"
        "mov %rax, descriptor_gap_result(%rip)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "2: pop %r14\n"
        "pop %r13\n"
        "pop %r12\n"
        "ret\n");

/* A CLONE_FILES thread that spins with no system call until *stop is set. */
long native_spin(word flags, word stack, volatile long *stop);
__asm__(".global native_spin\n"
        "native_spin:\n"
        "push %r12\n"
        "mov %rdx, %r12\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 2f\n"
        "1: pause\n"
        "cmpq $0, (%r12)\n"
        "je 1b\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "2: pop %r12\n"
        "ret\n");

/* A CLONE_FILES thread that dup2s `denied` and `allowed` onto `target` in
 * turn until *stop is set, then exits. */
long native_dup2_alternate(word flags, word stack, word denied, word allowed, word target,
                           volatile long *stop);
__asm__(".global native_dup2_alternate\n"
        "native_dup2_alternate:\n"
        "push %r12\n"
        "push %r13\n"
        "push %r14\n"
        "push %r15\n"
        "mov %rdx, %r12\n"
        "mov %rcx, %r13\n"
        "mov %r8, %r14\n"
        "mov %r9, %r15\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 2f\n"
        "1: mov $33, %eax\n"
        "mov %r12, %rdi\n"
        "mov %r14, %rsi\n"
        "syscall\n"
        "mov $33, %eax\n"
        "mov %r13, %rdi\n"
        "mov %r14, %rsi\n"
        "syscall\n"
        "cmpq $0, (%r15)\n"
        "je 1b\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "2: pop %r15\n"
        "pop %r14\n"
        "pop %r13\n"
        "pop %r12\n"
        "ret\n");

/* Append TEXT, or the decimal VALUE, to LINE at *LENGTH. */
static void append_text(char *line, word *length, const char *text)
{
    while (*text) line[(*length)++] = *text++;
}

static void append_decimal(char *line, word *length, long value)
{
    char digits[24];
    word at = sizeof digits;
    word magnitude = value < 0 ? -(word)value : (word)value;
    do digits[--at] = '0' + magnitude % 10; while (magnitude /= 10);
    if (value < 0) digits[--at] = '-';
    while (at < sizeof digits) line[(*length)++] = digits[at++];
}

/* A CLONE_THREAD child that exits at once. The kernel clears *ctid and wakes
 * its futex when the thread is gone. */
long native_thread_exit_spawn(word flags, word stack, volatile int *ctid);
__asm__(".global native_thread_exit_spawn\n"
        "native_thread_exit_spawn:\n"
        "mov %rdx, %r10\n"
        "xor %edx, %edx\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "1: ret\n");

/* A CLONE_THREAD child that runs ENTRY on its own stack and exits. */
long native_thread_entry(word flags, word stack, void (*entry)(void));
__asm__(".global native_thread_entry\n"
        "native_thread_entry:\n"
        "push %r12\n"
        "mov %rdx, %r12\n"
        "xor %edx, %edx\n"
        "xor %r10d, %r10d\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "call *%r12\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "1: pop %r12\n"
        "ret\n");

static volatile int thread_exec_leader, thread_exec_idle, thread_exec_moved;
static const char *thread_exec_argument;

static void thread_exec_sleep(word milliseconds)
{
    word pause[2] = {0, milliseconds * 1000000};
    call4(230, 1 /* CLOCK_MONOTONIC */, 0, (word)pause, 0);
}

/* Wait, for at most ten seconds, until a thread is blocked in FUTEX_WAIT on
 * CELL. Only a blocked thread can be moved to another futex, and moving it
 * does not wake it. */
static int thread_exec_blocked(volatile int *cell)
{
    for (int at = 0; at < 1000; ++at) {
        if (call6(202, (word)cell, 4 /* FUTEX_CMP_REQUEUE */, 0, 1,
                  (word)&thread_exec_moved, 0) == 1)
            return 1;
        thread_exec_sleep(10);
    }
    return 0;
}

static void thread_exec_run(void)
{
    const char *argv[] = {"/usr/bin/bash", thread_exec_argument, 0};
    if (!thread_exec_blocked(&thread_exec_leader)) return;
    /* The worker's own virtual descriptor, opened after the leader's
     * /proc/stat (10000) in the table they share, so it is 10001. */
    call3(2, (word)"/proc/version", 0, 0);
    call3(59, (word)argv[0], (word)argv, 0);
}

/* Run the fixture again with ARGUMENT from a second thread while this one,
 * the leader, opens a virtual /proc file after the worker exists and waits.
 * Returns only when that failed. */
static long thread_exec_from_thread(word stack_top, const char *argument)
{
    static const word limit[2] = {10, 0};
    thread_exec_argument = argument;
    if (native_thread_entry(0x50f00, stack_top, thread_exec_run) > 0) {
        /* Opened after thread creation: the worker shares this descriptor
         * table and must keep this fd (10000) across its exec, alongside the
         * worker's own /proc/version (10001). */
        call3(2, (word)"/proc/stat", 0, 0);
        call6(202, (word)&thread_exec_leader, 0 /* FUTEX_WAIT */, 0, (word)limit, 0, 0);
    }
    return 99;
}

/* The exit status of child PID, or -1 if it has none after ten seconds. */
static long thread_exec_wait(long pid)
{
    int status = 0;
    for (int at = 0; pid > 0 && at < 1000; ++at) {
        long waited = call4(61, pid, (word)&status, 1 /* WNOHANG */, 0);
        if (waited != 0) return waited == pid && (status & 0x7f) == 0 ? status >> 8 : -1;
        thread_exec_sleep(10);
    }
    return -1;
}

/* A host path to cgroup.procs too long for the virtual kernel tree (192
 * bytes), which the test harness creates as a plain file. */
#define TABLE_LONG_CGROUP_PROCS                                                \
    "/sys/fs/cgroup/./././././././././././././././././././././././././././././" \
    "./././././././././././././././././././././././././././././././././././." \
    "/./././././././././././././././././././././././././././long/cgroup.procs"

static volatile long table_unshare_first, table_unshare_last;
static volatile long table_unshare_closed, table_unshare_read, table_unshare_done;

/* In a thread: close a range with CLOSE_RANGE_UNSHARE, then read fd 10000. */
static void table_unshare_run(void)
{
    char buffer[8];
    table_unshare_closed = call3(436, table_unshare_first, table_unshare_last, 2);
    table_unshare_read = call3(0, 10000, (word)buffer, sizeof buffer);
    table_unshare_done = 1;
}

/* GINUX_FIXTURE: FILE-METHOD=UID:GID, or the error the call returned. */
static void print_owner(const char *file, const char *method, long result,
                        unsigned int uid, unsigned int gid)
{
    char line[96];
    word length = 0;
    append_text(line, &length, "GINUX_FIXTURE: ");
    append_text(line, &length, file);
    append_text(line, &length, "-");
    append_text(line, &length, method);
    append_text(line, &length, "=");
    if (result != 0) {
        append_decimal(line, &length, result);
    } else {
        append_decimal(line, &length, uid);
        append_text(line, &length, ":");
        append_decimal(line, &length, gid);
    }
    line[length++] = '\n';
    call3(1, 1, (word)line, length);
}

/* The owner of PATH through every stat-family call: fstat of an open
 * descriptor and newfstatat of it with AT_EMPTY_PATH, stat, lstat as glibc
 * issues it (newfstatat with AT_SYMLINK_NOFOLLOW; lstat(2) itself is not in
 * catalog 2), newfstatat and statx. x86-64 struct stat has st_uid and st_gid
 * at 32-bit words 7 and 8; struct statx has stx_mask at word 0 and stx_uid
 * and stx_gid at words 5 and 6, valid with STATX_UID and STATX_GID (0x18) in
 * the mask. */
static void report_owners(const char *file, const char *path)
{
    unsigned int st[36], sx[64];
    long fd = call3(2, (word)path, 0 /* O_RDONLY */, 0), result;
    st[7] = st[8] = 0;
    result = call3(5, fd, (word)st, 0);
    print_owner(file, "fstat", result, st[7], st[8]);
    st[7] = st[8] = 0;
    result = call4(262, fd, (word)"", (word)st, 0x1000 /* AT_EMPTY_PATH */);
    print_owner(file, "fstatat-empty", result, st[7], st[8]);
    call3(3, fd, 0, 0);
    st[7] = st[8] = 0;
    result = call3(4, (word)path, (word)st, 0);
    print_owner(file, "stat", result, st[7], st[8]);
    st[7] = st[8] = 0;
    result = call4(262, (word)-100, (word)path, (word)st, 0x100 /* AT_SYMLINK_NOFOLLOW */);
    print_owner(file, "lstat", result, st[7], st[8]);
    st[7] = st[8] = 0;
    result = call4(262, (word)-100, (word)path, (word)st, 0);
    print_owner(file, "fstatat", result, st[7], st[8]);
    sx[0] = sx[5] = sx[6] = 0;
    result = call5(332, (word)-100, (word)path, 0, 0x7ff /* STATX_BASIC_STATS */, (word)sx);
    if (result == 0 && (sx[0] & 0x18) != 0x18) result = -1000;
    print_owner(file, "statx", result, sx[5], sx[6]);
}

/* A CLONE_THREAD child that runs entry() and exits. With CLONE_CHILD_CLEARTID
 * in flags, the kernel clears *ctid and wakes its futex when the thread is
 * gone. */
long native_thread_run(word flags, word stack, word ctid, void (*entry)(void));
__asm__(".global native_thread_run\n"
        "native_thread_run:\n"
        "push %r12\n"
        "mov %rcx, %r12\n"
        "mov %rdx, %r10\n"
        "xor %edx, %edx\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "call *%r12\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "1: pop %r12\n"
        "ret\n");

/* Wait, bounded, until the kernel has cleared the join cell of a thread. */
static void identity_join_thread(volatile int *cell)
{
    static const word step[2] = {0, 100000000};
    for (int at = 0; *cell && at < 30; ++at)
        call6(202, (word)cell, 0 /* FUTEX_WAIT */, 1, (word)step, 0, 0);
}

static volatile long identity_pid = -1000, identity_tid = -1000, identity_priority = -1000;
static volatile long identity_limit = -1000, identity_link = -1000, identity_setpgid = -1000;
static volatile long identity_child, identity_fd;
static volatile long session_result = -1000, session_id = -1000;

static word path_text(char *out, word at, const char *text)
{
    while (*text) out[at++] = *text++;
    return at;
}

static word path_number(char *out, word at, long value)
{
    char digits[24];
    word count = 0;
    do digits[count++] = '0' + value % 10; while (value /= 10);
    while (count) out[at++] = digits[--count];
    return at;
}

/* The calls that name the caller's process, made by a thread. */
static void identity_thread(void)
{
    char path[48], link[48];
    word at;
    identity_pid = call3(39, 0, 0, 0);
    identity_tid = call3(186, 0, 0, 0);
    identity_priority = call3(140, 0 /* PRIO_PROCESS */, identity_pid, 0);
    identity_limit = call4(302, identity_pid, 7 /* RLIMIT_NOFILE */, 0, 0);
    at = path_text(path, 0, "/proc/");
    at = path_number(path, at, identity_pid);
    at = path_number(path, path_text(path, at, "/fd/"), identity_fd);
    path[at] = 0;
    long length = call3(89, (word)path, (word)link, sizeof link);
    identity_link = length == 9;
    for (word index = 0; index < 9 && identity_link; ++index)
        identity_link = link[index] == "/scenario"[index];
    identity_setpgid = call3(109, identity_child, identity_child, 0);
}

static void session_thread(void)
{
    session_result = call3(112, 0, 0, 0);
    session_id = call3(124, 0, 0, 0);
}

long native_fixture_main(const word *stack)
{
    char scenario[16] = {0};
    long fd = call3(2, (word)"/scenario", 0, 0);
    if (fd < 0 || call3(0, fd, (word)scenario, sizeof scenario - 1) <= 0) return 80;
    switch (scenario[0]) {
    case 'X': {
        /* Deterministic FS-T02 namespace commit window. The reader blocks in
         * a FIFO open while holding a shared namespace generation. After the
         * host releases the rename child, rename must remain stopped until a
         * later FIFO writer is admitted under another shared lease. Without
         * the commit barrier the directory replacement moves the FIFO before
         * its peer can open it. */
        static const char first[] = "/tmp/ginux-fs-a";
        static const char second[] = "/tmp/ginux-fs-b";
        static const char fifo[] = "/tmp/ginux-fs-a/gate";
        static const char moved_fifo[] = "/tmp/ginux-fs-b/gate";
        const word at_fdcwd = (word)(long)-100;
        int report[2] = {-1, -1}, statuses[3] = {0, 0, 0};
        char byte = 0;
        if (call3(83, (word)first, 0700, 0) < 0
            || call3(83, (word)second, 0700, 0) < 0
            || call3(133, (word)fifo, 0010600, 0) < 0
            || call3(293, (word)report, 0, 0) < 0)
            return 90;

        long reader = call3(57, 0, 0, 0);
        if (reader == 0) {
            long input = call3(2, (word)fifo, 0, 0);
            long read = input < 0 ? input : call3(0, input, (word)&byte, 1);
            call3(231, read == 1 && byte == 'x' ? 0 : 91, 0, 0);
        }
        if (reader < 0) return 92;

        long exchange = call3(57, 0, 0, 0);
        if (exchange == 0) {
            call3(3, report[0], 0, 0);
            if (call3(0, 0, (word)&byte, 1) != 1
                || call3(1, report[1], (word)"r", 1) != 1)
                call3(231, 93, 0, 0);
            long result = call3(82, (word)first, (word)second, 0);
            call3(231, result == 0 ? 0 : 94, 0, 0);
        }
        if (exchange < 0) return 95;
        call3(3, report[1], 0, 0);
        if (call3(0, report[0], (word)&byte, 1) != 1) return 96;
        print("GINUX_FIXTURE: fs-commit-exchange-entering=1\n");
        /* The host writes this byte only after observing the exchange task in
         * a persistent tracing stop. */
        if (call3(0, 0, (word)&byte, 1) != 1) return 97;

        long writer = call3(57, 0, 0, 0);
        if (writer == 0) {
            long output = call3(2, (word)fifo, 1, 0);
            long wrote = output < 0 ? output : call3(1, output, (word)"x", 1);
            call3(231, wrote == 1 ? 0 : 98, 0, 0);
        }
        if (writer < 0) return 99;

        long waited_reader = call4(61, reader, (word)&statuses[0], 0, 0);
        long waited_writer = call4(61, writer, (word)&statuses[1], 0, 0);
        long waited_exchange = call4(61, exchange, (word)&statuses[2], 0, 0);
        char stat[144];
        long moved = call4(262, at_fdcwd, (word)moved_fifo, (word)stat, 0);
        int passed = waited_reader == reader && waited_writer == writer
                     && waited_exchange == exchange
                     && statuses[0] == 0 && statuses[1] == 0 && statuses[2] == 0
                     && moved == 0;
        print_result("GINUX_FIXTURE: fs-commit-reader=", statuses[0] == 0);
        print_result("GINUX_FIXTURE: fs-commit-peer=", statuses[1] == 0);
        print_result("GINUX_FIXTURE: fs-commit-exchange=", statuses[2] == 0);
        print_result("GINUX_FIXTURE: fs-commit-object-moved-after=", moved == 0);
        if (!passed) return 100;

        /* A task killed while blocked in the host open syscall must release
         * only its own read lease. The waiting rename then commits without a
         * stale owner or a replacement task inheriting authority. */
        static const char death_first[] = "/tmp/ginux-fs-c";
        static const char death_second[] = "/tmp/ginux-fs-d";
        static const char death_fifo[] = "/tmp/ginux-fs-c/gate";
        static const char death_moved_fifo[] = "/tmp/ginux-fs-d/gate";
        int death_report[2] = {-1, -1}, death_statuses[2] = {0, 0};
        if (call3(83, (word)death_first, 0700, 0) < 0
            || call3(83, (word)death_second, 0700, 0) < 0
            || call3(133, (word)death_fifo, 0010600, 0) < 0
            || call3(293, (word)death_report, 0, 0) < 0)
            return 101;

        long doomed_reader = call3(57, 0, 0, 0);
        if (doomed_reader == 0) {
            (void)call3(2, (word)death_fifo, 0, 0);
            call3(231, 102, 0, 0);
        }
        if (doomed_reader < 0) return 103;

        long death_exchange = call3(57, 0, 0, 0);
        if (death_exchange == 0) {
            call3(3, death_report[0], 0, 0);
            if (call3(0, 0, (word)&byte, 1) != 1
                || call3(1, death_report[1], (word)"d", 1) != 1)
                call3(231, 104, 0, 0);
            long result = call3(82, (word)death_first, (word)death_second, 0);
            call3(231, result == 0 ? 0 : 105, 0, 0);
        }
        if (death_exchange < 0) return 106;
        call3(3, death_report[1], 0, 0);
        if (call3(0, death_report[0], (word)&byte, 1) != 1) return 107;
        print("GINUX_FIXTURE: fs-commit-death-exchange-entering=1\n");

        long waited_doomed = call4(61, doomed_reader, (word)&death_statuses[0], 0, 0);
        long waited_death_exchange = call4(61, death_exchange, (word)&death_statuses[1], 0, 0);
        long death_moved = call4(262, at_fdcwd, (word)death_moved_fifo, (word)stat, 0);
        int death_passed = waited_doomed == doomed_reader
                           && waited_death_exchange == death_exchange
                           && death_statuses[0] != 0 && death_statuses[1] == 0
                           && death_moved == 0;
        print_result("GINUX_FIXTURE: fs-commit-death-reader-reaped=",
                     waited_doomed == doomed_reader && death_statuses[0] != 0);
        print_result("GINUX_FIXTURE: fs-commit-death-release=",
                     death_statuses[1] == 0 && death_moved == 0);
        return death_passed ? 0 : 108;
    }
    case '3': {
        /* A link target of 512 bytes or more, reaching a denied directory by
         * way of a short-looking prefix: /tmp///...///x/../../denied/file. */
        static char target[600];
        const char tail[] = "/../../denied/file";
        word length = 0;
        target[length++] = '/';
        target[length++] = 't';
        target[length++] = 'm';
        target[length++] = 'p';
        while (length < 511) target[length++] = '/';
        target[length++] = 'x';
        for (word at = 0; tail[at]; ++at) target[length++] = tail[at];
        target[length] = 0;
        long made = call3(83, (word)"/tmp/x", 0700, 0);
        long linked = call3(88, (word)target, (word)"/tmp/l", 0);
        long fd = call3(2, (word)"/tmp/l", 01 | 01000 /* O_WRONLY|O_TRUNC */, 0);
        print_result("GINUX_FIXTURE: long-link-setup=", made == 0 && linked == 0);
        print_result("GINUX_FIXTURE: long-link-open=", fd);
        if (fd >= 0) call3(3, fd, 0, 0);
        return 0;
    }
    case 'f': {
        /* fork: the native loop has no child supervision, so it must be denied. */
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) {
            print("GINUX_FIXTURE: unsupervised child ran\n");
            return 0;
        }
        print_result("GINUX_FIXTURE: fork=", pid);
        return 0;
    }
    case 'g': {
        /* owner: fcntl cannot set up signal-driven I/O; descriptor and
         * status flags still work on the test's stdout pipe. */
        struct { int type, pid; } owner = {1 /* F_OWNER_PID */, 0};
        long flags = call3(72, 1, 3, 0);
        print_result("GINUX_FIXTURE: setown=", call3(72, 1, 8, 0));
        print_result("GINUX_FIXTURE: setown-ex=", call3(72, 1, 15, (word)&owner));
        print_result("GINUX_FIXTURE: setsig=", call3(72, 1, 10, 15));
        print_result("GINUX_FIXTURE: async=", call3(72, 1, 4, flags | 020000));
        print_result("GINUX_FIXTURE: nonblock=", call3(72, 1, 4, flags | 04000));
        call3(72, 1, 4, flags);
        return 0;
    }
    case 'q': {
        print_result("GINUX_FIXTURE: fioasync=", call3(16, -1, 0x5452, 0));
        print_result("GINUX_FIXTURE: fiosetown=", call3(16, -1, 0x8901, 0));
        print_result("GINUX_FIXTURE: siocspgrp=", call3(16, -1, 0x8902, 0));
        print_result("GINUX_FIXTURE: high-fioasync=", call3(16, -1, 0xfeed000000005452UL, 0));
        print_result("GINUX_FIXTURE: tcgets=", call3(16, -1, 0x5401, 0));
        return 0;
    }
    case 't': {
        /* A plain SIGTRAP stop between syscalls; uname stays denied before and
         * after it unless supervision has lost track of entry and exit stops. */
        char buffer[6 * 65];
        print_result("GINUX_FIXTURE: uname-before=", call3(63, (word)buffer, 0, 0));
        __asm__ volatile("int3");
        print_result("GINUX_FIXTURE: uname-after=", call3(63, (word)buffer, 0, 0));
        return 0;
    }
    case 'T': {
        /* A thread takes a plain SIGTRAP stop while the leader spins without
         * syscalls, so supervision fails the instance with a traced thread
         * still alive. Native supervision denies nanosleep, and a write or
         * exit by the leader would race the thread's stop. */
        word stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        const word thread = 0x50f00; /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
        long created = native_thread_trap(thread, stack + 16384);
        if (created > 0)
            for (volatile long spin = 0; spin < 4000000000L; ++spin) {}
        print_result("GINUX_FIXTURE: thread=", created);
        return 0;
    }
    case 'i': {
        /* int 0x80 eax=2 is i386 fork; it must not be read as x86-64 open.
         * rsi = 0 makes it pass the x86-64 open flag check. */
        long pid;
        __asm__ volatile("int $0x80" : "=a"(pid) : "a"(2L), "b"(0L), "c"(0L), "d"(0L), "S"(0L)
                         : "memory");
        if (pid == 0) {
            print("GINUX_FIXTURE: unsupervised child ran\n");
            return 0;
        }
        print_result("GINUX_FIXTURE: int80-fork=", pid);
        return 0;
    }
    case 'v': {
        /* Thread identity: set_tid_address returns the caller's tid, which
         * for a single-threaded task equals getpid, and FUTEX_LOCK_PI on a
         * free word stores the caller's tid in it, also with flag bits above
         * the command (1024). Neither may expose the host tid next to the
         * virtual pid. */
        static int clear_tid;
        static int pi_word;
        static int pi_flags_word;
        print_result("GINUX_FIXTURE: set_tid_address=", call3(218, (word)&clear_tid, 0, 0));
        print_result("GINUX_FIXTURE: getpid=", call3(39, 0, 0, 0));
        print_result("GINUX_FIXTURE: gettid=", call3(186, 0, 0, 0));
        print_result("GINUX_FIXTURE: futex_lock_pi=", call4(202, (word)&pi_word, 6 | 128, 0, 0));
        print_result("GINUX_FIXTURE: pi_word=", pi_word);
        print_result("GINUX_FIXTURE: futex_lock_pi_flags=",
                     call4(202, (word)&pi_flags_word, 6 | 128 | 1024, 0, 0));
        print_result("GINUX_FIXTURE: pi_flags_word=", pi_flags_word);
        return 0;
    }
    case 'Y': {
        /* scripts/test-native-yield-broker.py releases each sched_yield with
         * a byte on stdin and interrupts the first two while the paranoid
         * broker holds their notifications. Without SA_RESTART an
         * interrupted yield returns -EINTR. */
        struct { word handler, flags, restorer, mask; } action = {
            (word)yield_signal_handler, 0x04000000 /* SA_RESTORER */, (word)sigchld_restorer, 0};
        static const char *const labels[] = {"GINUX_FIXTURE: yield-before-receive=",
                                             "GINUX_FIXTURE: yield-before-reply=",
                                             "GINUX_FIXTURE: yield-after=", 0};
        char go;
        if (call4(13, 10, (word)&action, 0, 8) != 0) return 82;
        for (const char *const *label = labels; *label; ++label) {
            if (call3(0, 0, (word)&go, 1) != 1) return 83;
            print_result(*label, call3(24, 0, 0, 0));
        }
        print_result("GINUX_FIXTURE: yield-signals=", yield_signals);
        return 0;
    }
    case 'y': {
        unsigned char info[112];
        for (word i = 0; i < sizeof info; ++i) info[i] = 0xaa;
        long result = call3(99, (word)info, 0, 0);
        word private = 1;
        for (word i = 0; i < sizeof info; ++i) {
            if ((i < 32 || i >= 40) && (i < 104 || i >= 108))
                private &= info[i] == 0;
        }
        print_result("GINUX_FIXTURE: sysinfo=", result);
        print_result("GINUX_FIXTURE: sysinfo-private=", private);
        print_result("GINUX_FIXTURE: totalram=", *(unsigned long *)(info + 32));
        print_result("GINUX_FIXTURE: mem-unit=", *(unsigned int *)(info + 104));
        print_result("GINUX_FIXTURE: sysinfo-null=", call3(99, 0, 0, 0));
        return 0;
    }
    case 'o': {
        static char input[1024 * 1024 + 1];
        long input_fd = call3(2, (word)"/large", 0, 0);
        if (input_fd < 0) return 82;
        print_result("GINUX_FIXTURE: read=", call3(0, input_fd, (word)input, sizeof input));
        print_result("GINUX_FIXTURE: pread=", call4(17, input_fd, (word)input, sizeof input, 0));
        return 0;
    }
    case 'r': {
        static char random[512];
        print_result("GINUX_FIXTURE: getrandom=", call3(318, (word)random, sizeof random, 0));
        return 0;
    }
    case '4': {
        /* A write open of /proc/self/fd/N writes the file N names, and a
         * link of it names that file again. The test denies /locked and
         * makes /locked/file world-writable, so only the write-deny list
         * can refuse these. fds[1] is an O_PATH descriptor of a symlink to
         * /locked/file, whose reopen or followed link reaches that file.
         * fds[2] is a file the workload creates in /tmp; linking it through
         * /proc/self/fd with a directory as olddirfd must still work. */
        static const char original[] = "original";
        char paths[3][32], content[16];
        long fds[3], result, directory;
        word matches = 1;
        fds[0] = call3(2, (word)"/locked/file", 0, 0);
        print_result("GINUX_FIXTURE: locked-read-open=", fds[0] >= 0);
        if (fds[0] < 0) return 90;
        print_result("GINUX_FIXTURE: locked-symlink=",
                     call3(88, (word)"/locked/file", (word)"/tmp/locked-link", 0));
        fds[1] = call3(2, (word)"/tmp/locked-link", 010000000 | 0400000 /* O_PATH|O_NOFOLLOW */, 0);
        print_result("GINUX_FIXTURE: locked-link-path-open=", fds[1] >= 0);
        if (fds[1] < 0) return 91;
        fds[2] = call3(2, (word)"/tmp/allowed-file", 01101 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
        print_result("GINUX_FIXTURE: allowed-create=", fds[2] >= 0);
        if (fds[2] < 0) return 93;
        print_result("GINUX_FIXTURE: allowed-write=", call3(1, fds[2], (word)"allowed", 7));
        directory = call3(2, (word)"/tmp", 0200000 /* O_DIRECTORY */, 0);
        print_result("GINUX_FIXTURE: allowed-directory=", directory >= 0);
        if (directory < 0) return 94;
        for (word i = 0; i < 3; ++i) {
            const char *prefix = "/proc/self/fd/";
            char digits[8];
            word length = 0, count = 0, value = fds[i];
            while (*prefix) paths[i][length++] = *prefix++;
            do digits[count++] = '0' + value % 10; while (value /= 10);
            while (count) paths[i][length++] = digits[--count];
            paths[i][length] = 0;
        }
        result = call3(2, (word)paths[0], 01001 /* O_WRONLY|O_TRUNC */, 0);
        print_result("GINUX_FIXTURE: locked-write-open=", result < 0 ? result : 1);
        result = call4(257, -100, (word)paths[0], 01001, 0);
        print_result("GINUX_FIXTURE: locked-write-openat=", result < 0 ? result : 1);
        result = call4(257, -100, (word)paths[1], 01001, 0);
        print_result("GINUX_FIXTURE: locked-link-write-openat=", result < 0 ? result : 1);
        result = call4(257, -100, (word)paths[1], 01 | 0400000 /* O_WRONLY|O_NOFOLLOW */, 0);
        print_result("GINUX_FIXTURE: locked-link-nofollow-openat=", result < 0 ? result : 1);
        print_result("GINUX_FIXTURE: locked-hardlink=",
                     call5(265, -100, (word)paths[0], -100, (word)"/tmp/locked-alias", 0));
        print_result("GINUX_FIXTURE: locked-hardlink-follow=",
                     call5(265, fds[0], (word)paths[1], -100, (word)"/tmp/locked-alias-follow",
                           0x400 /* AT_SYMLINK_FOLLOW */));
        result = call3(2, (word)"/tmp/locked-alias", 01001, 0);
        print_result("GINUX_FIXTURE: locked-alias-write-open=", result < 0 ? result : 1);
        print_result("GINUX_FIXTURE: allowed-hardlink=",
                     call5(265, directory, (word)paths[2], -100, (word)"/tmp/allowed-alias", 0));
        result = call4(257, -100, (word)paths[0], 0, 0);
        print_result("GINUX_FIXTURE: locked-read-reopen=", result < 0 ? result : 1);
        if (result < 0) return 92;
        print_result("GINUX_FIXTURE: locked-read=", call3(0, result, (word)content, sizeof content));
        result = call3(2, (word)paths[0], 0, 0);
        print_result("GINUX_FIXTURE: locked-read-reopen-open=", result < 0 ? result : 1);
        if (result < 0) return 95;
        if (call3(0, result, (word)content, sizeof content) != 8) matches = 0;
        for (word i = 0; i < 8; ++i) matches &= content[i] == original[i];
        print_result("GINUX_FIXTURE: locked-read-content=", matches);
        return 0;
    }
    case '+': {
        /* The supervisor makes systemd's propagation link, a linkat of
         * /proc/self/fd/N to a name under /run/systemd/propagate, itself.
         * /propagate-outside names a host directory the test owns, next to
         * the instance root. Neither `..` nor a symlink the workload plants
         * inside or in place of the propagation directory may take the link
         * there, and fd 0, a host file outside the instance root, may not
         * get a name. Links into real directories still work: of a file, of
         * an O_TMPFILE file as systemd makes them, and with a name longer
         * than 384 bytes. */
        char outside[256], sources[2][32], long_path[448];
        const char *prefix;
        long fds[2], read;
        word length;
        long fd = call3(2, (word)"/propagate-outside", 0, 0);
        if (fd < 0) return 90;
        read = call3(0, fd, (word)outside, sizeof outside - 1);
        call3(3, fd, 0, 0);
        if (read <= 0) return 91;
        outside[read] = 0;
        fds[0] = call3(2, (word)"/tmp/propagate-file", 01101 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
        print_result("GINUX_FIXTURE: propagate-create=", fds[0] >= 0);
        if (fds[0] < 0) return 92;
        print_result("GINUX_FIXTURE: propagate-write=", call3(1, fds[0], (word)"propagated", 10));
        print_result("GINUX_FIXTURE: propagate-mkdir=",
                     call3(83, (word)"/run/systemd/propagate", 0755, 0));
        print_result("GINUX_FIXTURE: propagate-stage-mkdir=",
                     call3(83, (word)"/run/systemd/propagate/.os-release-stage", 0755, 0));
        fds[1] = call3(2, (word)"/run/systemd/propagate/.os-release-stage",
                       020200001 /* O_TMPFILE|O_WRONLY */, 0644);
        print_result("GINUX_FIXTURE: propagate-tmpfile=", fds[1] >= 0);
        if (fds[1] < 0) return 93;
        print_result("GINUX_FIXTURE: propagate-tmpfile-write=",
                     call3(1, fds[1], (word)"tmpfile", 7));
        for (word i = 0; i < 2; ++i) {
            char digits[8];
            word count = 0, value = fds[i];
            length = 0;
            prefix = "/proc/self/fd/";
            while (*prefix) sources[i][length++] = *prefix++;
            do digits[count++] = '0' + value % 10; while (value /= 10);
            while (count) sources[i][length++] = digits[--count];
            sources[i][length] = 0;
        }
        print_result("GINUX_FIXTURE: propagate-link=",
                     call5(265, -100, (word)sources[0], -100,
                           (word)"/run/systemd/propagate/.os-release-stage/os-release",
                           0x400 /* AT_SYMLINK_FOLLOW */));
        print_result("GINUX_FIXTURE: propagate-tmpfile-link=",
                     call5(265, -100, (word)sources[1], -100,
                           (word)"/run/systemd/propagate/.os-release-stage/tmpfile", 0x400));
        length = 0;
        prefix = "/run/systemd/propagate/";
        while (*prefix) long_path[length++] = *prefix++;
        while (length < 223) long_path[length++] = 'd';
        long_path[length] = 0;
        print_result("GINUX_FIXTURE: propagate-long-mkdir=", call3(83, (word)long_path, 0755, 0));
        long_path[length++] = '/';
        while (length < 424) long_path[length++] = 'l';
        long_path[length] = 0;
        print_result("GINUX_FIXTURE: propagate-long-link=",
                     call5(265, -100, (word)sources[0], -100, (word)long_path, 0x400));
        /* Four `..` from the propagation directory leave the instance root. */
        print_result("GINUX_FIXTURE: propagate-dotdot-link=",
                     call5(265, -100, (word)sources[0], -100,
                           (word)"/run/systemd/propagate/../../../../propagate-outside/dotdot",
                           0x400));
        print_result("GINUX_FIXTURE: propagate-dot-link=",
                     call5(265, -100, (word)sources[0], -100,
                           (word)"/run/systemd/propagate/./dot", 0x400));
        print_result("GINUX_FIXTURE: propagate-host-link=",
                     call5(265, -100, (word)"/proc/self/fd/0", -100,
                           (word)"/run/systemd/propagate/host", 0x400));
        print_result("GINUX_FIXTURE: propagate-inner-symlink=",
                     call3(88, (word)outside, (word)"/run/systemd/propagate/outside", 0));
        print_result("GINUX_FIXTURE: propagate-inner-link=",
                     call5(265, -100, (word)sources[0], -100,
                           (word)"/run/systemd/propagate/outside/inner", 0x400));
        print_result("GINUX_FIXTURE: propagate-rename=",
                     call3(82, (word)"/run/systemd/propagate", (word)"/run/systemd/propagated", 0));
        print_result("GINUX_FIXTURE: propagate-symlink=",
                     call3(88, (word)outside, (word)"/run/systemd/propagate", 0));
        print_result("GINUX_FIXTURE: propagate-escape-link=",
                     call5(265, -100, (word)sources[0], -100,
                           (word)"/run/systemd/propagate/escaped", 0x400));
        return 0;
    }
    case 'N': {
        struct address { unsigned short family, port; unsigned address; char zero[8]; };
        struct iovec { void *base; word length; };
        struct message {
            void *name; unsigned name_length, name_padding;
            struct iovec *iov; word iov_count;
            void *control; word control_length;
            unsigned flags, flags_padding;
        };
        struct multimessage { struct message message; unsigned length, padding; };
        struct address allowed = {2, 0xa146, 0x0100007f, {0}}; /* 18081 */
        struct address denied = {2, 0xa246, 0x0100007f, {0}}; /* 18082 */
        struct address unsupported = {1, 0, 0, {0}};
        char payload = 'x';
        static char oversized[17000];
        struct iovec iov = {&payload, 1}, large = {oversized, sizeof oversized};
        struct iovec many[17];
        struct message allowed_message = {&allowed, sizeof allowed, 0, &iov, 1, 0, 0, 0, 0};
        struct message denied_message = {&denied, sizeof denied, 0, &iov, 1, 0, 0, 0, 0};
        struct message connected_message = {0, 0, 0, &iov, 1, 0, 0, 0, 0};
        struct message large_message = {&allowed, sizeof allowed, 0, &large, 1, 0, 0, 0, 0};
        struct message many_message = {&allowed, sizeof allowed, 0, many, 17, 0, 0, 0, 0};
        struct multimessage batch[17] = {0};
        long receiver = call3(41, 2, 2, 0), sender = call3(41, 2, 2, 0);
        if (receiver < 0 || sender < 0 || call3(49, receiver, (word)&allowed, sizeof allowed) < 0)
            return 89;
        print_result("GINUX_FIXTURE: sendto-allowed=",
                     call6(44, sender, (word)&payload, 1, 0, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: sendto-denied=",
                     call6(44, sender, (word)&payload, 1, 0, (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: sendmsg-allowed=", call3(46, sender, (word)&allowed_message, 0));
        print_result("GINUX_FIXTURE: sendmsg-denied=", call3(46, sender, (word)&denied_message, 0));
        batch[0].message = allowed_message; batch[1].message = allowed_message;
        print_result("GINUX_FIXTURE: sendmmsg-allowed=", call4(307, sender, (word)batch, 2, 0));
        print_result("GINUX_FIXTURE: sendmmsg-lengths=", batch[0].length == 1 && batch[1].length == 1);
        batch[0].message = denied_message;
        print_result("GINUX_FIXTURE: sendmmsg-denied=", call4(307, sender, (word)batch, 1, 0));
        print_result("GINUX_FIXTURE: sendto-family=",
                     call6(44, sender, (word)&payload, 1, 0, (word)&unsupported, sizeof unsupported));
        print_result("GINUX_FIXTURE: sendmsg-oversized=", call3(46, sender, (word)&large_message, 0));
        print_result("GINUX_FIXTURE: sendmsg-many-iov=", call3(46, sender, (word)&many_message, 0));
        print_result("GINUX_FIXTURE: sendmmsg-many=", call4(307, sender, (word)batch, 17, 0));
        print_result("GINUX_FIXTURE: connect=", call3(42, sender, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: connected-sendto=",
                     call6(44, sender, (word)&payload, 1, 0, 0, 0));
        print_result("GINUX_FIXTURE: connected-sendmsg=",
                     call3(46, sender, (word)&connected_message, 0));
        return 0;
    }
    case 'A': {
        /* Every descriptor alias of a managed socket must retain the same
         * network authority. The exec at the end runs this scenario again
         * with "alias-exec" and verifies descriptor-local CLOEXEC state. */
        struct address { unsigned short family, port; unsigned address; char zero[8]; };
        struct iovec { void *base; word length; };
        struct message {
            void *name; unsigned name_length, name_padding;
            struct iovec *iov; word iov_count;
            void *control; word control_length;
            unsigned flags, flags_padding;
        };
        struct multimessage { struct message message; unsigned length, padding; };
        const char *expected = "alias-exec";
        const char *argument = stack[0] > 1 ? (const char *)stack[2] : "";
        while (*expected && *argument == *expected) ++argument, ++expected;
        static struct address allowed = {2, 0xa146, 0x0100007f, {0}}; /* 18081 */
        static struct address denied = {2, 0xa246, 0x0100007f, {0}}; /* 18082 */
        char payload = 'a';
        if (*expected == 0 && *argument == 0) {
            print_result("GINUX_FIXTURE: socket-exec-dropped=",
                         call3(72, 110, 1 /* F_GETFD */, 0) == -9
                         && call3(72, 111, 1, 0) == -9
                         && call3(72, 112, 1, 0) == -9
                         && call3(72, 113, 1, 0) == -9
                         && call3(72, 114, 1, 0) == -9);
            print_result("GINUX_FIXTURE: socket-exec-kept=",
                         call3(72, 115, 1, 0) == 0 && call3(72, 116, 1, 0) == 0);
            print_result("GINUX_FIXTURE: socket-exec-policy=",
                         call6(44, 116, (word)&payload, 1, 0,
                               (word)&denied, sizeof denied));
            return 0;
        }

        long sender = call3(41, 2, 2, 0);
        if (sender < 0) return 92;
        long duplicate = call3(32, sender, 0, 0);
        long duplicate2 = call3(33, sender, 100, 0);
        long duplicate3 = call3(292, sender, 101, 0);
        long fcntl_duplicate = call3(72, sender, 0 /* F_DUPFD */, 102);
        long fcntl_cloexec = call3(72, sender, 1030 /* F_DUPFD_CLOEXEC */, 103);
        print_result("GINUX_FIXTURE: socket-alias-created=",
                     duplicate >= 0 && duplicate2 == 100 && duplicate3 == 101
                     && fcntl_duplicate >= 102 && fcntl_cloexec >= 103);
        print_result("GINUX_FIXTURE: socket-dup-denied=",
                     call6(44, duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: socket-dup2-denied=",
                     call6(44, duplicate2, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: socket-dup3-denied=",
                     call6(44, duplicate3, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: socket-fcntl-denied=",
                     call6(44, fcntl_duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: socket-fcntl-cloexec-denied=",
                     call6(44, fcntl_cloexec, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: socket-alias-allowed=",
                     call6(44, duplicate, (word)&payload, 1, 0,
                           (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: socket-connect=",
                     call3(42, sender, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: socket-connect-alias=",
                     call3(42, duplicate, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: socket-connected-alias=",
                     call6(44, duplicate, (word)&payload, 1, 0, 0, 0));

        long translated = call3(41, 2, 2, 0);
        long translated_alias = translated >= 0 ? call3(32, translated, 0, 0) : -1;
        struct address observed = {0};
        unsigned observed_length = sizeof observed;
        print_result("GINUX_FIXTURE: socket-translated-bind=",
                     translated_alias >= 0
                     && call3(49, translated, (word)&allowed, sizeof allowed) == 0);
        print_result("GINUX_FIXTURE: socket-translated-alias=",
                     call3(51, translated_alias, (word)&observed,
                           (word)&observed_length) == 0
                     && observed.port == allowed.port);

        long route = call3(41, 16 /* AF_NETLINK */, 3 /* SOCK_RAW */, 0);
        long route_alias = route >= 0 ? call3(32, route, 0, 0) : -1;
        print_result("GINUX_FIXTURE: netlink-alias-fail-closed=",
                     route == -97 && route_alias == -1);

        /* Failed descriptor mutations do not change the surviving alias. */
        print_result("GINUX_FIXTURE: socket-dup3-invalid=",
                     call3(292, duplicate, 105, 1));
        print_result("GINUX_FIXTURE: socket-after-failed-dup=",
                     call6(44, duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        call3(33, duplicate, 106, 0);
        print_result("GINUX_FIXTURE: socket-dup2-invalid=", call3(33, -1, 106, 0));
        print_result("GINUX_FIXTURE: socket-after-failed-replace=",
                     call6(44, 106, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: socket-close-range-invalid=",
                     call3(436, duplicate, duplicate, 8));
        print_result("GINUX_FIXTURE: socket-after-failed-close-range=",
                     call6(44, duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        print_result("GINUX_FIXTURE: socket-close-invalid=", call3(3, -1, 0, 0));
        print_result("GINUX_FIXTURE: socket-after-failed-close=",
                     call6(44, duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));

        /* A non-sharing fork receives a descriptor-table copy. */
        int status = 0;
        call3(33, duplicate, 108, 0);
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) call3(231, call3(3, 108, 0, 0) == 0 ? 0 : 1, 0, 0);
        if (pid > 0) call4(61, pid, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: socket-private-fork=",
                     status == 0 && call6(44, 108, (word)&payload, 1, 0,
                                           (word)&denied, sizeof denied) == -1);

        /* CLONE_FILES shares one authoritative table: closing in the child
         * invalidates the parent's alias too. */
        call3(33, duplicate, 107, 0);
        pid = call5(56, 0x400 /* CLONE_FILES */ | 17, 0, 0, 0, 0);
        if (pid == 0) call3(231, call3(3, 107, 0, 0) == 0 ? 0 : 1, 0, 0);
        if (pid > 0) call4(61, pid, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: socket-shared-close=",
                     status == 0 && call6(44, 107, (word)&payload, 1, 0,
                                           (word)&denied, sizeof denied) == -9);

        /* Replacement, close and close_range remove only their aliases. */
        call3(33, fd, duplicate2, 0);
        print_result("GINUX_FIXTURE: socket-replaced=",
                     call6(44, duplicate2, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied) == -88);
        call3(3, duplicate3, 0, 0);
        print_result("GINUX_FIXTURE: socket-closed=",
                     call6(44, duplicate3, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied) == -9);
        call3(436, fcntl_duplicate, fcntl_duplicate, 0);
        print_result("GINUX_FIXTURE: socket-close-range=",
                     call6(44, fcntl_duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied) == -9);
        print_result("GINUX_FIXTURE: socket-survivor-denied=",
                     call6(44, duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));

        /* SCM_RIGHTS is rejected before the host can enqueue the message. */
        struct control { word length; int level, kind, passed, padding; };
        struct iovec iov = {&payload, 1};
        struct control control = {20, 1 /* SOL_SOCKET */, 1 /* SCM_RIGHTS */,
                                  (int)fd, 0};
        struct message message = {0, 0, 0, &iov, 1,
                                  &control, sizeof control, 0, 0};
        int pair[2] = {-1, -1};
        if (call4(53, 1, 2 | 04000 /* SOCK_NONBLOCK */, 0, (word)pair) < 0) return 93;
        print_result("GINUX_FIXTURE: scm-rights-denied=",
                     call3(46, pair[0], (word)&message, 0));
        struct multimessage multiple = {message, 0, 0};
        print_result("GINUX_FIXTURE: scm-rights-multiple-denied=",
                     call4(307, pair[0], (word)&multiple, 1, 0));
        struct message received = {0, 0, 0, &iov, 1, &control, sizeof control, 0, 0};
        print_result("GINUX_FIXTURE: scm-rights-not-received=",
                     call3(47, pair[1], (word)&received, 0) == -11);

        /* Capacity is checked before the host creates an untracked alias. */
        long capacity = 0;
        int capacity_count = 0;
        while (capacity_count < 80
               && (capacity = call3(72, duplicate, 0 /* F_DUPFD */, 200)) >= 0)
            ++capacity_count;
        print_result("GINUX_FIXTURE: socket-alias-capacity=",
                     capacity == -24 /* EMFILE */ && capacity_count > 0);
        print_result("GINUX_FIXTURE: socket-after-capacity=",
                     call6(44, duplicate, (word)&payload, 1, 0,
                           (word)&denied, sizeof denied));
        call3(436, 200, 1000, 0);

        /* CLOEXEC belongs to aliases, not to their shared socket object. */
        call3(292, duplicate, 110, 0x80000 /* O_CLOEXEC */);
        call3(72, duplicate, 1030 /* F_DUPFD_CLOEXEC */, 111);
        call3(72, call3(72, duplicate, 0 /* F_DUPFD */, 112),
              2 /* F_SETFD */, 1 /* FD_CLOEXEC */);
        call3(16, call3(72, duplicate, 0, 113), 0x5451 /* FIOCLEX */, 0);
        call3(72, duplicate, 0, 114);
        call3(436, 114, 114, 4 /* CLOSE_RANGE_CLOEXEC */);
        call3(292, duplicate, 115, 0x80000);
        call3(16, 115, 0x5450 /* FIONCLEX */, 0);
        call3(33, duplicate, 116, 0);
        word exec_argv[] = {(word)"/usr/bin/bash", (word)"alias-exec", 0};
        word exec_env[] = {0};
        print_result("GINUX_FIXTURE: socket-exec=",
                     call3(59, (word)"/usr/bin/bash", (word)exec_argv, (word)exec_env));
        return 0;
    }
    case 'I': {
        /* A host peer may attach descriptors to an otherwise ordinary Unix
         * stream. Ginux must reclaim every installed descriptor and report
         * EPERM before this task resumes after recvmsg or recvmmsg. */
        struct local_address { unsigned short family; char path[108]; };
        struct iovec { void *base; word length; };
        struct message {
            void *name; unsigned name_length, name_padding;
            struct iovec *iov; word iov_count;
            void *control; word control_length;
            unsigned flags, flags_padding;
        };
        struct multimessage { struct message message; unsigned length, padding; };
        static struct local_address server = {1, "/tmp/inbound-rights.sock"};
        char payload = 0;
        struct iovec iov = {&payload, 1};
        word control[16] = {0};
        struct message message = {0, 0, 0, &iov, 1,
                                  control, sizeof control, 0, 0};
        long receiver = call3(41, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
        if (receiver < 0
            || call3(42, receiver, (word)&server, sizeof server) < 0
            || call3(1, receiver, (word)"1", 1) != 1) return 94;
        long received = call3(47, receiver, (word)&message, 0);
        int *passed = (int *)((char *)control + 16);
        print_result("GINUX_FIXTURE: inbound-rights-recvmsg=", received);
        print_result("GINUX_FIXTURE: inbound-rights-recvmsg-closed=",
                     received == -1 && message.control_length >= 24
                     && call3(72, passed[0], 1 /* F_GETFD */, 0) == -9
                     && call3(72, passed[1], 1, 0) == -9);

        for (word index = 0; index < sizeof control / sizeof control[0]; ++index)
            control[index] = 0;
        message.control_length = sizeof control;
        struct multimessage multiple = {message, 0, 0};
        if (call3(1, receiver, (word)"2", 1) != 1) return 95;
        received = call5(299, receiver, (word)&multiple, 1, 0, 0);
        passed = (int *)((char *)control + 16);
        print_result("GINUX_FIXTURE: inbound-rights-recvmmsg=", received);
        print_result("GINUX_FIXTURE: inbound-rights-recvmmsg-closed=",
                     received == -1 && multiple.message.control_length >= 24
                     && call3(72, passed[0], 1 /* F_GETFD */, 0) == -9);
        return 0;
    }
    case 'J': {
        /* A signal queued while Ginux closes denied inbound SCM_RIGHTS must
         * run only after every received fd is closed and recvmsg is restored. */
        struct local_address { unsigned short family; char path[108]; };
        struct iovec { void *base; word length; };
        struct message {
            void *name; unsigned name_length, name_padding;
            struct iovec *iov; word iov_count;
            void *control; word control_length;
            unsigned flags, flags_padding;
        };
        static struct local_address server = {1, "/tmp/inbound-rights.sock"};
        char payload = 0;
        struct iovec iov = {&payload, 1};
        word control[16] = {0};
        struct message message = {0, 0, 0, &iov, 1,
                                  control, sizeof control, 0, 0};
        struct { word handler, flags, restorer, mask; } action = {
            (word)replay_signal_handler, 0x04000004 /* SA_RESTORER | SA_SIGINFO */,
            (word)sigchld_restorer, 0};
        long receiver = call3(41, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
        if (receiver < 0
            || call3(42, receiver, (word)&server, sizeof server) < 0
            || call4(13, 10, (word)&action, 0, 8) != 0
            || call3(1, receiver, (word)"1", 1) != 1) return 94;
        print_result("GINUX_FIXTURE: replay-signal-context=", (word)replay_signal_context);
        print_result("GINUX_FIXTURE: replay-signal-ready=", 1);
        long received = call3(47, receiver, (word)&message, 0);
        int *passed = (int *)((char *)control + 16);
        print_result("GINUX_FIXTURE: inbound-rights-signal-recvmsg=", received);
        print_result("GINUX_FIXTURE: inbound-rights-signal-closed=",
                     received == -1 && message.control_length >= 24
                     && call3(72, passed[0], 1 /* F_GETFD */, 0) == -9
                     && call3(72, passed[1], 1, 0) == -9);
        print_replay_signal(receiver, (word)&message);
        return 0;
    }
    case 'U': {
        /* The outer regression mutates this message after Ginux snapshots it.
         * The host must still see the original pathname and payload. */
        struct local_address { unsigned short family; char path[108]; };
        struct iovec { void *base; word length; };
        struct message {
            void *name; unsigned name_length, name_padding;
            struct iovec *iov; word iov_count;
            void *control; word control_length;
            unsigned flags, flags_padding;
        };
        static struct local_address destination = {1, "/tmp/unix-snap-a.sock"};
        static char payload = 'A';
        struct iovec iov = {&payload, 1};
        struct message message = {&destination, sizeof destination, 0, &iov, 1,
                                  0, 0, 0, 0};
        long sender = call3(41, 1 /* AF_UNIX */, 2 /* SOCK_DGRAM */, 0);
        if (sender < 0) return 96;
        print_result("GINUX_FIXTURE: unix-race-address=", (word)&destination);
        print_result("GINUX_FIXTURE: unix-race-payload=", (word)&payload);
        print_result("GINUX_FIXTURE: unix-race-send=",
                     call3(46, sender, (word)&message, 0));
        print_result("GINUX_FIXTURE: unix-race-mutated=",
                     payload == 'B' && destination.path[15] == 'b');
        return 0;
    }
    case 'W': {
        struct local_address { unsigned short family; char path[108]; };
        struct local_address abstract = {1, {0, 'g', 'i', 'n', 'u', 'x'}};
        char payload = 'x';
        long local = call3(41, 1, 2, 0);
        long route = call3(41, 16, 3, 0);
        if (local < 0) return 91;
        print_result("GINUX_FIXTURE: abstract-unix-send=",
                     call6(44, local, (word)&payload, 1, 0, (word)&abstract, sizeof abstract));
        print_result("GINUX_FIXTURE: netlink-socket=", route);
        return 0;
    }
    case '5': {
        if (scenario[1] == 'm') {
            print_result("GINUX_FIXTURE: inherited-memfd-ftruncate=", call3(77, 0, 123, 0));
            print_result("GINUX_FIXTURE: inherited-memfd-fallocate=", call4(285, 0, 0, 0, 234));
            return 0;
        }
        if (scenario[1] == 'f') {
            long memfd = call3(319, (word)"x", 0, 0);
            int pipe_fds[2] = {-1, -1};
            print_result("GINUX_FIXTURE: fchmod-empty-deny-memfd=",
                         memfd < 0 ? -1000 : call3(91, memfd, 0600, 0));
            print_result("GINUX_FIXTURE: fchmod-empty-deny-pipe=",
                         call3(293, (word)pipe_fds, 0, 0) < 0
                             ? -1000 : call3(91, pipe_fds[1], 0600, 0));
            print_result("GINUX_FIXTURE: fchmod-empty-deny-memfd-setid=",
                         memfd < 0 ? -1000 : call3(91, memfd, 02755, 0));
            print_result("GINUX_FIXTURE: fchmod-empty-deny-null-fd=",
                         call3(91, 240, 0, 0));
            return 0;
        }
        /* Metadata changes through a denied file: timestamps and xattrs. */
        static long stamp[4] = {1000000000, 0, 1000000000, 0};
        long denied = call3(2, (word)"/deny/file", 0 /* O_RDONLY */, 0);
        long allowed = call3(2, (word)"/allowed", 0, 0);
        long directory = call3(2, (word)"/deny", 0x10000 /* O_DIRECTORY */, 0);
        if (denied < 0 || allowed < 0 || directory < 0) return 93;
        print_result("GINUX_FIXTURE: metadata-futimens-denied=",
                     call4(280, denied, 0, (word)stamp, 0));
        print_result("GINUX_FIXTURE: metadata-utimensat-denied=",
                     call4(280, -100 /* AT_FDCWD */, (word)"/deny/file", (word)stamp, 0));
        print_result("GINUX_FIXTURE: metadata-utimensat-relative-denied=",
                     call4(280, directory, (word)"file", (word)stamp, 0));
        print_result("GINUX_FIXTURE: metadata-utimensat-symlink-followed-denied=",
                     call4(280, -100, (word)"/via-link", (word)stamp, 0));
        print_result("GINUX_FIXTURE: metadata-utimensat-empty-denied=",
                     call4(280, denied, (word)"", (word)stamp, 0x1000 /* AT_EMPTY_PATH */));
        print_result("GINUX_FIXTURE: metadata-fsetxattr-denied=",
                     call5(190, denied, (word)"user.ginux", (word)"x", 1, 0));
        print_result("GINUX_FIXTURE: metadata-fremovexattr-denied=",
                     call3(199, denied, (word)"user.ginux", 0));
        /* ftruncate and fallocate mutate the file through the descriptor.
         * On this O_RDONLY descriptor the kernel itself would fail them
         * (EINVAL / EBADF, FMODE_WRITE required); the supervisor write-deny
         * judgment must win first and return EPERM, exactly as futimens and
         * fsetxattr do on the same descriptor above. A write-open descriptor
         * to a denied path cannot be obtained inside the guest (open-time
         * judgment denies it); an inherited or pre-policy write descriptor
         * is the real-world bypass this guard closes. */
        print_result("GINUX_FIXTURE: metadata-ftruncate-denied=",
                     call3(77, denied, 0, 0));
        print_result("GINUX_FIXTURE: metadata-fallocate-denied=",
                     call4(285, denied, 0, 0, 4096));
        print_result("GINUX_FIXTURE: metadata-utimensat-allowed=",
                     call4(280, -100, (word)"/allowed", (word)stamp, 0));
        print_result("GINUX_FIXTURE: metadata-futimens-allowed=",
                     call4(280, allowed, 0, (word)stamp, 0));
        {
            /* ftruncate/fallocate need a write-open descriptor; /allowed is
             * outside the deny list so the open-time judgment admits it. */
            long writable = call3(2, (word)"/allowed", 1 /* O_WRONLY */, 0);
            print_result("GINUX_FIXTURE: metadata-ftruncate-allowed=",
                         call3(77, writable, 1, 0));
            print_result("GINUX_FIXTURE: metadata-fallocate-allowed=",
                         call4(285, writable, 0, 0, 4096));
        }
        /* Same syscalls on the O_RDONLY *allowed* descriptor: no policy deny,
         * so the kernel FMODE_WRITE check shows through (EINVAL / EBADF).
         * This proves the -1 on the denied descriptor above is the policy. */
        print_result("GINUX_FIXTURE: metadata-ftruncate-readonly-allowed=",
                     call3(77, allowed, 1, 0));
        print_result("GINUX_FIXTURE: metadata-fallocate-readonly-allowed=",
                     call4(285, allowed, 0, 0, 4096));
        print_result("GINUX_FIXTURE: metadata-utimensat-empty-allowed=",
                     call4(280, allowed, (word)"", (word)stamp, 0x1000));
        print_result("GINUX_FIXTURE: metadata-utimensat-symlink-itself-allowed=",
                     call4(280, -100, (word)"/via-link", (word)stamp, 0x100 /* AT_SYMLINK_NOFOLLOW */));
        /* fchmodat2(fd, "", mode, AT_EMPTY_PATH) acts on the descriptor's file. */
        print_result("GINUX_FIXTURE: metadata-fchmodat2-empty-denied=",
                     call4(452, denied, (word)"", 0600, 0x1000));
        print_result("GINUX_FIXTURE: metadata-fchmodat2-empty-allowed=",
                     call4(452, allowed, (word)"", 0600, 0x1000));
        {
            int pipe_fds[2] = {-1, -1};
            print_result("GINUX_FIXTURE: metadata-empty-pipe-denied=",
                         call3(293, (word)pipe_fds, 0, 0) < 0
                             ? -1000 : call4(452, pipe_fds[0], (word)"", 0600, 0x1000));
        }
        /* AT_FDCWD with an empty path acts on the working directory. */
        print_result("GINUX_FIXTURE: metadata-cwd-chdir-allowed=", call3(80, (word)"/allowdir", 0, 0));
        print_result("GINUX_FIXTURE: metadata-cwd-empty-allowed=",
                     call4(280, -100, (word)"", (word)stamp, 0x1000));
        print_result("GINUX_FIXTURE: metadata-cwd-chdir-denied=", call3(80, (word)"/deny", 0, 0));
        print_result("GINUX_FIXTURE: metadata-cwd-empty-denied=",
                     call4(280, -100, (word)"", (word)stamp, 0x1000));
        /* A memfd has no instance path and no name a deny entry could cover:
         * sizing it works. A pipe stays refused, as does stdin, which the
         * test makes an unlinked file called "memfd:x" in the denied
         * directory: its name is judged, not recognised as a memfd. */
        {
            long memfd = call3(319, (word)"x", 0, 0);
            print_result("GINUX_FIXTURE: metadata-memfd-created=", memfd >= 0);
            print_result("GINUX_FIXTURE: metadata-memfd-ftruncate=", call3(77, memfd, 100, 0));
            print_result("GINUX_FIXTURE: metadata-memfd-ftruncate-size=",
                         call3(8, memfd, 0, 2 /* SEEK_END */));
            print_result("GINUX_FIXTURE: metadata-memfd-fallocate=",
                         call4(285, memfd, 0, 0, 200));
            print_result("GINUX_FIXTURE: metadata-memfd-fallocate-size=",
                         call3(8, memfd, 0, 2));
            print_result("GINUX_FIXTURE: metadata-memfd-futimens-denied=",
                         call4(280, memfd, 0, (word)stamp, 0));
            print_result("GINUX_FIXTURE: metadata-memfd-fsetxattr-denied=",
                         call6(190, memfd, (word)"user.ginux", (word)"denied", 6, 0, 0));
            print_result("GINUX_FIXTURE: metadata-memfd-fchmod-denied=",
                         call3(91, memfd, 0600, 0));
            int pipe_fds[2] = {-1, -1};
            long pipe_ok = call3(293, (word)pipe_fds, 0, 0) == 0;
            print_result("GINUX_FIXTURE: metadata-pipe-ftruncate-denied=",
                         !pipe_ok ? -1000 : call3(77, pipe_fds[1], 0, 0));
            print_result("GINUX_FIXTURE: metadata-pipe-fchmod-denied=",
                         !pipe_ok ? -1000 : call3(91, pipe_fds[1], 0600, 0));
            print_result("GINUX_FIXTURE: metadata-named-memfd-ftruncate-denied=",
                         call3(77, 0, 0, 0));
        }
        return 0;
    }
    case ';': {
        /* stdin is a writable descriptor of a denied file. One thread puts
         * it and an allowed file onto number 7 in turn while this one
         * truncates 7 to one byte: each call must be judged and run on the
         * same file, so the denied file never shrinks. */
        static volatile long stop;
        static long stamp[2];
        word stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        word spin_stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        long allowed = call3(2, (word)"/allowed", 1 /* O_WRONLY */, 0);
        long accepted = 0, refused = 0, other = 0, size = 4;
        if (allowed < 0 || call3(33, allowed, 7, 0) != 7) return 93;
        /* The instance has one CPU. A thread that only spins keeps the
         * resumed ftruncate caller waiting, which gives the other thread's
         * dup2 time to land between the judgment and the call. */
        if (native_spin(0x50f00, spin_stack + 16384, &stop) <= 0) return 95;
        if (native_dup2_alternate(0x50f00, stack + 16384, 0, allowed, 7, &stop) <= 0) return 94;
        call3(228, 1 /* CLOCK_MONOTONIC */, (word)stamp, 0);
        long start = stamp[0] * 1000 + stamp[1] / 1000000;
        for (;;) {
            for (int round = 0; round < 64; ++round) {
                long result = call3(77, 7, 1, 0);
                if (result == 0) ++accepted;
                else if (result == -1) ++refused;
                else ++other;
            }
            size = call3(8, 0, 0, 2 /* SEEK_END */);
            call3(228, 1, (word)stamp, 0);
            if (size != 4 || stamp[0] * 1000 + stamp[1] / 1000000 - start >= 2000) break;
        }
        stop = 1;
        print_result("GINUX_FIXTURE: resize-race-allowed-seen=", accepted > 0);
        print_result("GINUX_FIXTURE: resize-race-denied-seen=", refused > 0);
        print_result("GINUX_FIXTURE: resize-race-other=", other);
        print_result("GINUX_FIXTURE: resize-race-denied-size=", size);
        return 0;
    }
    case 'R': {
        struct address { unsigned short family, port; unsigned address; char zero[8]; };
        static struct address allowed = {2, 0xa146, 0x0100007f, {0}};
        char payload = 'x', received = 0;
        long receiver = call3(41, 2, 2, 0), sender = call3(41, 2, 2, 0);
        if (receiver < 0 || sender < 0 || call3(49, receiver, (word)&allowed, sizeof allowed) < 0)
            return 90;
        print_result("GINUX_FIXTURE: network-race-address=", (word)&allowed);
        print_result("GINUX_FIXTURE: network-race-send=",
                     call6(44, sender, (word)&payload, 1, 0, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: network-race-recv=",
                     call6(45, receiver, (word)&received, 1, 0, 0, 0));
        print_result("GINUX_FIXTURE: network-race-mutated=", allowed.port == 0xa246);
        return 0;
    }
    case 'B': {
        struct address { unsigned short family, port; unsigned address; char zero[8]; };
        static struct address allowed = {2, 0xa146, 0x0100007f, {0}};
        struct address actual = {0};
        unsigned actual_length = sizeof actual;
        long socket = call3(41, 2, 2, 0);
        if (socket < 0) return 97;
        print_result("GINUX_FIXTURE: network-race-address=", (word)&allowed);
        print_result("GINUX_FIXTURE: network-race-bind=",
                     call3(49, socket, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: network-race-bound-allowed=",
                     call3(51, socket, (word)&actual, (word)&actual_length) == 0
                     && actual.port == 0xa146);
        print_result("GINUX_FIXTURE: network-race-mutated=", allowed.port == 0xa246);
        return 0;
    }
    case 'D': {
        struct address { unsigned short family, port; unsigned address; char zero[8]; };
        static struct address allowed = {2, 0xa146, 0x0100007f, {0}};
        char payload = 'x', received = 0;
        long receiver = call3(41, 2, 2, 0), sender = call3(41, 2, 2, 0);
        if (receiver < 0 || sender < 0
            || call3(49, receiver, (word)&allowed, sizeof allowed) < 0)
            return 98;
        print_result("GINUX_FIXTURE: network-race-address=", (word)&allowed);
        print_result("GINUX_FIXTURE: network-race-connect=",
                     call3(42, sender, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: network-race-connected-send=",
                     call6(44, sender, (word)&payload, 1, 0, 0, 0));
        print_result("GINUX_FIXTURE: network-race-connected-recv=",
                     call6(45, receiver, (word)&received, 1, 0, 0, 0));
        print_result("GINUX_FIXTURE: network-race-mutated=", allowed.port == 0xa246);
        return 0;
    }
    case 'd': {
        /* descriptors: the launcher passed a host directory as 239, 242 and
         * 300; only the protected null (240) and console (241) stay open. */
        print_result("GINUX_FIXTURE: fd-239=", call3(72, 239, 1, 0));
        print_result("GINUX_FIXTURE: fd-240=", call3(72, 240, 1, 0));
        print_result("GINUX_FIXTURE: fd-241=", call3(72, 241, 1, 0));
        print_result("GINUX_FIXTURE: fd-242=", call3(72, 242, 1, 0));
        print_result("GINUX_FIXTURE: fd-300=", call3(72, 300, 1, 0));
        return 0;
    }
    case 's': {
        /* SIGCHLD reaches a handler (systemd profile, where fork is
         * supervised): the parent catches SIGCHLD with a handler that writes
         * to a pipe, as OpenRC, busybox and shells do, forks a child that
         * exits, then polls the pipe. systemd reads SIGCHLD from a signalfd
         * instead, so it never depends on this delivery. */
        struct kernel_sigaction {
            word handler, flags, restorer, mask;
        } action = {(word)sigchld_handler, 0x04000000 /* SA_RESTORER */,
                    (word)sigchld_restorer, 0};
        struct pollfd_word {
            int fd;
            short events, revents;
        } poll_fd;
        int fds[2];
        int start_fds[2];
        int userspace = scenario[7] == '-';
        int status = 0;
        long pid;
        if (call4(293, (word)fds, 0, 0, 0) < 0) return 82;
        if (userspace && call4(293, (word)start_fds, 0, 0, 0) < 0) return 83;
        sigchld_pipe = fds[1];
        print_result("GINUX_FIXTURE: sigaction=", call4(13, 17, (word)&action, 0, 8));
        pid = call3(57, 0, 0, 0);
        if (pid == 0) {
            char go;
            if (userspace && call3(0, start_fds[0], (word)&go, 1) != 1) return 84;
            return 7;
        }
        print_result("GINUX_FIXTURE: fork-ok=", pid > 0);
        if (userspace) {
            /* Let the child exit only after the parent is ready to stay in
             * userspace. No poll or other syscall can supply an exit stop
             * while the parent waits for the actual signal handler. */
            if (call3(1, start_fds[1], (word)"g", 1) != 1) return 85;
            while (!sigchld_seen) __asm__ volatile("pause");
            print_result("GINUX_FIXTURE: sigchld-userspace=", sigchld_seen);
        }
        poll_fd.fd = fds[0];
        poll_fd.events = 1; /* POLLIN */
        poll_fd.revents = 0;
        long ready;
        /* A handler run interrupts the poll (EINTR) or makes the pipe readable. */
        do ready = call3(7, (word)&poll_fd, 1, 2000);
        while (ready == -4);
        print_result("GINUX_FIXTURE: sigchld-poll=", ready);
        print_result("GINUX_FIXTURE: sigchld-handled=", sigchld_seen);
        print_result("GINUX_FIXTURE: wait-ok=", call4(61, -1, (word)&status, 0, 0) == pid);
        print_result("GINUX_FIXTURE: child-status=", (status >> 8) & 0xff);
        return 0;
    }
    case 'p': {
        /* waitid(P_PIDFD), as systemd 258+ waits for its children: the result
         * names the child by its virtual pid. A pidfd of a non-child is
         * ECHILD and a descriptor that is not a pidfd is EBADF. */
        struct { int signo, error, code, pad, pid, uid, status, rest[25]; } info = {0};
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) return 7;
        long pidfd = call3(434, pid, 0, 0);
        long self = call3(434, call3(39, 0, 0, 0), 0, 0);
        print_result("GINUX_FIXTURE: pidfd-open-ok=", pidfd >= 0 && self >= 0);
        print_result("GINUX_FIXTURE: waitid-self=", call5(247, 3, self, (word)&info, 4, 0));
        print_result("GINUX_FIXTURE: waitid-not-pidfd=", call5(247, 3, 1, (word)&info, 4, 0));
        print_result("GINUX_FIXTURE: waitid-invalid=", call5(247, 3, -1, (word)&info, 4, 0));
        print_result("GINUX_FIXTURE: waitid-high=", call5(247, 3, (word)pidfd | 0xfeed000000000000UL, (word)&info, 0x01000004, 0));
        print_result("GINUX_FIXTURE: waitid=", call5(247, 3, pidfd, (word)&info, 4, 0));
        print_result("GINUX_FIXTURE: waited-child=", info.pid == pid);
        print_result("GINUX_FIXTURE: child-status=", info.status);
        return 0;
    }
    case 'b': {
        /* Early denials of virtual-pid lookups: each must finish its audit
         * record, or the next audited syscall waits on the audit lock. */
        struct { int signo, error, code, pad, pid, uid, status, rest[25]; } info = {0};
        print_result("GINUX_FIXTURE: pidfd-open-unknown=", call3(434, 0x7ffffff0, 0, 0));
        print_result("GINUX_FIXTURE: waitid-unknown-pid=", call5(247, 1, 0x7ffffff0, (word)&info, 4, 0));
        print_result("GINUX_FIXTURE: waitid-bad-type=", call5(247, 7, 1, (word)&info, 4, 0));
        print_result("GINUX_FIXTURE: getpid-after=", call3(39, 0, 0, 0) > 0);
        return 0;
    }
    case 'c': {
        /* clone3 CLONE_INTO_CGROUP, as glibc 2.41+ posix_spawn starts every
         * systemd 258+ service: the cgroup is a directory of the virtual tree. */
        struct {
            word flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls,
                set_tid, set_tid_size, cgroup;
        } args = {0};
        int status = 0;
        long cgroup = call3(2, (word)"/sys/fs/cgroup", 0x10000 /* O_DIRECTORY */, 0);
        args.flags = 0x200000000UL; /* CLONE_INTO_CGROUP */
        args.exit_signal = 17;
        args.cgroup = (word)cgroup;
        args.cgroup = (word)-1;
        print_result("GINUX_FIXTURE: clone3-invalid=", call3(435, (word)&args, sizeof args, 0));
        args.cgroup = 1;
        print_result("GINUX_FIXTURE: clone3-ordinary=", call3(435, (word)&args, sizeof args, 0));
        args.cgroup = (word)cgroup;
        long pid = call3(435, (word)&args, sizeof args, 0);
        if (pid == 0) return 7;
        print_result("GINUX_FIXTURE: cgroup-open-ok=", cgroup >= 0);
        print_result("GINUX_FIXTURE: clone3-ok=", pid > 0);
        print_result("GINUX_FIXTURE: wait-ok=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid);
        print_result("GINUX_FIXTURE: child-status=", (status >> 8) & 0xff);
        return 0;
    }
    case 'C': {
        /* Configured-native process creation must apply the same managed
         * shape policy before either clone ABI can reach the host kernel. */
        word stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        const word unsafe = 0x00800000 | 0x00000100 | 17; /* UNTRACED|VM|SIGCHLD */
        print_result("GINUX_FIXTURE: clone-untraced=",
                     call6(56, unsafe, stack + 16384, 0, 0, 0, 0));
        struct {
            word flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls,
                set_tid, set_tid_size, cgroup;
        } args = {0};
        args.flags = 0x00800000 | 0x00000100; /* UNTRACED|VM */
        args.exit_signal = 17;
        args.stack = stack;
        args.stack_size = 16384;
        print_result("GINUX_FIXTURE: clone3-untraced=",
                     call3(435, (word)&args, sizeof args, 0));
        return 0;
    }
    case ':': {
        /* A musl pthread_create passes the legacy CLONE_DETACHED bit (0x400000)
         * in its clone flags; Linux ignores it for clone(2) and refuses it in
         * clone3 with EINVAL. */
        static volatile long ran;
        static volatile int ptid, ctid;
        static char tls[64];
        word stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        /* VM|FS|FILES|SIGHAND|SETTLS|THREAD|SYSVSEM|PARENT_SETTID|CHILD_CLEARTID|DETACHED */
        long created;
        ctid = -1;
        created = native_thread_flag(0x7d0f00, stack + 16384, (word)&ptid, (word)&ctid,
                                     (word)tls, &ran);
        while (created > 0 && ctid != 0)
            call6(202, (word)&ctid, 0 /* FUTEX_WAIT */, (word)ctid, 0, 0, 0);
        print_result("GINUX_FIXTURE: detached-thread=", created > 0 && ran == 1 && ctid == 0);
        struct {
            word flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls,
                set_tid, set_tid_size, cgroup;
        } args = {0};
        args.flags = 0x400000; /* DETACHED alone: claim admits it, the kernel refuses */
        args.exit_signal = 17;
        print_result("GINUX_FIXTURE: detached-clone3=", native_clone_spawn(&args, sizeof args));
        /* The refused call must leave the clone state usable: a plain clone3
         * fork still works and its child is reaped. */
        int status = -1;
        args.flags = 0;
        long pid = native_clone_spawn(&args, sizeof args);
        print_result("GINUX_FIXTURE: clone3-after-refusal=",
                     pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        return 0;
    }
    case '<': {
        /* A child belongs to the process, so any thread of it may wait for
         * the child, whichever thread created it. */
        /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|CHILD_CLEARTID. Every thread gets a join
         * cell, so none is still running when the scenario ends. */
        const word thread = 0x250f00;
        volatile int joined = 1;
        volatile long result = -1000;
        volatile int status = -1;
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) call3(231, 7, 0, 0);
        /* A second thread waits for the main thread's child by pid. */
        word stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        if (pid > 0 && native_thread_wait4(thread, stack + 16384, pid, &status, &result,
                                           &joined) > 0) {
            wait_for_cell(&result, -1000);
            join_thread(&joined);
        }
        print_result("GINUX_FIXTURE: thread-waits-main-child=", result == pid && status == 1792);
        /* The main thread waits for a child a second thread created. */
        result = -1000;
        status = -1;
        stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        joined = 1;
        if (native_thread_fork(thread, stack + 16384, &result, &joined) > 0) {
            wait_for_cell(&result, -1000);
            join_thread(&joined);
        }
        print_result("GINUX_FIXTURE: main-waits-thread-child=",
                     result > 0 && call4(61, result, (word)&status, 0, 0) == result
                         && status == 1792);
        /* A process that is no child of this one is still ECHILD. */
        result = -1000;
        stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        joined = 1;
        if (native_thread_wait4(thread, stack + 16384, call3(39, 0, 0, 0), 0, &result,
                                &joined) > 0) {
            wait_for_cell(&result, -1000);
            join_thread(&joined);
        }
        print_result("GINUX_FIXTURE: thread-waits-non-child=", result);
        /* SIGCHLD belongs to the process. With the main thread blocking it,
         * the kernel can only deliver it to the second thread, whose handler
         * must run. */
        struct kernel_sigaction {
            word handler, flags, restorer, mask;
        } action = {(word)thread_sigchld_handler, 0x04000000 /* SA_RESTORER */,
                    (word)sigchld_restorer, 0};
        const word sigchld_set = 1 << 16;
        volatile long thread_tid = 0, stop = 0;
        int child_status = -1;
        stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        if (call4(13, 17, (word)&action, 0, 8) != 0) return 82;
        joined = 1;
        if (native_thread_idle(thread, stack + 16384, &thread_tid, &stop, &joined) <= 0)
            return 83;
        wait_for_cell(&thread_tid, 0);
        if (thread_tid == 0 || call4(14, 0 /* SIG_BLOCK */, (word)&sigchld_set, 0, 8) != 0)
            return 84;
        pid = call3(57, 0, 0, 0);
        if (pid == 0) call3(231, 7, 0, 0);
        wait_for_cell(&thread_sigchld_tid, 0);
        print_result("GINUX_FIXTURE: thread-gets-sigchld=",
                     pid > 0 && thread_sigchld_tid == thread_tid);
        if (pid > 0) call4(61, pid, (word)&child_status, 0, 0);
        stop = 1;
        join_thread(&joined);
        return 0;
    }
    case '@': {
        /* scripts/test-native-supervision.py runs this with [access] uid =
         * 1000 and gid = 1000 while the workload runs as another host uid. A
         * file the workload made reads as owned by geteuid and getegid
         * through every stat-family call; any other owner (/scenario is
         * root's, /other-owned is 4242:4243) reads as 65534, uid and gid
         * separately: /mixed-uid has the workload's host uid and another
         * gid, /mixed-gid the reverse. */
        unsigned int euid = (unsigned int)call3(107, 0, 0, 0);
        print_owner("process", "geteuid", 0, euid, (unsigned int)call3(108, 0, 0, 0));
        call3(3, call4(2, (word)"/tmp/owner-probe", 0x241 /* O_WRONLY|O_CREAT|O_TRUNC */,
                       0644, 0), 0, 0);
        report_owners("own", "/tmp/owner-probe");
        report_owners("root", "/scenario");
        report_owners("other", "/other-owned");
        report_owners("mixed-uid", "/mixed-uid");
        report_owners("mixed-gid", "/mixed-gid");
        /* A statx with a NULL buffer fails with EFAULT and must not make the
         * next fstat be read as a struct statx. */
        unsigned int st[36];
        long null_statx = call5(332, (word)-100, (word)"/tmp/owner-probe", 0,
                                0x7ff /* STATX_BASIC_STATS */, 0);
        long probe = call3(2, (word)"/tmp/owner-probe", 0 /* O_RDONLY */, 0);
        long probed = call3(5, probe, (word)st, 0);
        print_result("GINUX_FIXTURE: statx-null-buffer=", null_statx);
        print_owner("own", "fstat-after-null-statx", probed, st[7], st[8]);
        print_result("GINUX_FIXTURE: own-mode-after-null-statx=", st[6] & 0170000);
        return 0;
    }
    case '6': {
        /* A low descriptor is an ordinary descriptor: after close(0), a
         * read-only open lands on 0 and fchmod on it is judged by its file. */
        call3(3, 0, 0, 0);
        long denied = call3(2, (word)"/denied/secret", 0, 0);
        print_result("GINUX_FIXTURE: low-fd-denied-open=", denied == 0);
        print_result("GINUX_FIXTURE: low-fd-denied-fchmod=", call3(91, 0, 0777, 0) == -1);
        call3(3, 0, 0, 0);
        long allowed = call3(2, (word)"/open/file", 0, 0);
        print_result("GINUX_FIXTURE: low-fd-allowed-open=", allowed == 0);
        print_result("GINUX_FIXTURE: low-fd-allowed-fchmod=", call3(91, 0, 0600, 0) == 0);
        return 0;
    }
    case 'a': {
        struct clone_args { word flags, pidfd, child_tid, parent_tid, exit_signal,
            stack, stack_size, tls, set_tid, set_tid_size, cgroup; };
        long cgroup = call3(2, (word)"/sys/fs/cgroup", 0x10000, 0);
        struct clone_args *args = (void *)call6(9, 0, 4096, 3, 0x22, -1, 0);
        if ((word)args > (word)-4096) return 83;
        args->flags = 0x300000000UL; /* INTO_CGROUP and CLEAR_SIGHAND */
        args->exit_signal = 17; args->cgroup = cgroup;
        struct { word handler, flags, restorer, mask; } action = {0x1234, 0, 0, 0}, old = {0};
        if (call4(13, 10, (word)&action, 0, 8) != 0) return 84;
        if (call3(10, (word)args, 4096, 1) != 0) return 85;
        long pid = call3(435, (word)args, sizeof *args, 0);
        if (pid == 0) {
            if (call4(13, 10, 0, (word)&old, 8) != 0 || old.handler != 0) return 86;
            return args->flags == 0x300000000UL ? 7 : 87;
        }
        int status = 0;
        print_result("GINUX_FIXTURE: readonly-clone=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        print_result("GINUX_FIXTURE: readonly-unchanged=", args->flags == 0x300000000UL);
        pid = native_clone_spawn(args, 96); /* zero extension tail */
        print_result("GINUX_FIXTURE: clone-zero-tail=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        int child_pidfd = -1;
        call3(10, (word)args, 4096, 3);
        args->flags = 0x300001000UL; /* preserve the declared PIDFD output */
        args->pidfd = (word)&child_pidfd;
        call3(10, (word)args, 4096, 1);
        pid = native_clone_spawn(args, 88);
        print_result("GINUX_FIXTURE: clone-pidfd=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792 && child_pidfd >= 0 && call3(72, child_pidfd, 1, 0) == 1);
        print_result("GINUX_FIXTURE: pidfd-input=", args->flags == 0x300001000UL && args->pidfd == (word)&child_pidfd);
        if (child_pidfd >= 0) call3(3, child_pidfd, 0, 0);
        call3(10, (word)args, 4096, 3);
        args->pidfd = 0;
        call3(10, (word)args, 4096, 1);
        word child_stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        call3(10, (word)args, 4096, 3);
        args->flags = 0x300004100UL; /* VM | VFORK | CLEAR_SIGHAND | INTO_CGROUP */
        args->stack = child_stack; args->stack_size = 16384;
        call3(10, (word)args, 4096, 1);
        pid = native_clone_spawn(args, 88);
        print_result("GINUX_FIXTURE: clone-vfork=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        print_result("GINUX_FIXTURE: vfork-unchanged=", args->flags == 0x300004100UL && args->stack == child_stack && args->stack_size == 16384);
        call3(10, (word)args, 4096, 3);
        args->flags = 0x300000000UL; args->stack = 0; args->stack_size = 0;
        call3(10, (word)args, 4096, 1);
        print_result("GINUX_FIXTURE: clone-short=", call3(435, (word)args, 63, 0));
        print_result("GINUX_FIXTURE: clone-large=", call3(435, (word)args, 4097, 0));
        print_result("GINUX_FIXTURE: clone-unreadable=", call3(435, 1, 88, 0));
        print_result("GINUX_FIXTURE: clone-short-cgroup=", call3(435, (word)args, 80, 0));
        call3(10, (word)args, 4096, 3);
        args->flags = 0x200010000UL; /* invalid THREAD without SIGHAND */
        call3(10, (word)args, 4096, 1);
        print_result("GINUX_FIXTURE: clone-kernel-error=", call3(435, (word)args, 88, 0));
        print_result("GINUX_FIXTURE: error-unchanged=", args->flags == 0x200010000UL);
        call3(10, (word)args, 4096, 3);
        ((char *)args)[88] = 1;
        print_result("GINUX_FIXTURE: clone-tail=", call3(435, (word)args, 89, 0));
        ((char *)args)[88] = 0;
        args->flags = 0; /* version 0 remains a real clone3 */
        pid = call3(435, (word)args, 64, 0);
        if (pid == 0) return 7;
        print_result("GINUX_FIXTURE: clone-version0=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        args->flags = 0x300000000UL;
        call3(10, (word)args, 4096, 1);
        const word reserved = 0x600000000000UL;
        print_result("GINUX_FIXTURE: snapshot-mmap=", call6(9, reserved, 4096, 3, 0x100022, -1, 0));
        print_result("GINUX_FIXTURE: snapshot-mprotect=", call3(10, reserved, 4096, 3));
        print_result("GINUX_FIXTURE: snapshot-munmap=", call3(11, reserved, 4096, 0));
        print_result("GINUX_FIXTURE: snapshot-madvise=", call3(28, reserved, 4096, 4));
        print_result("GINUX_FIXTURE: snapshot-mremap=", call6(25, (word)args, 4096, 4096, 3, reserved, 0));
        long repeated = 0;
        for (int round = 0; round < 160; ++round) {
            pid = call3(435, (word)args, 88, 0);
            if (pid == 0) return 7;
            if (pid <= 0 || call4(61, pid, (word)&status, 0, 0) != pid || status != 1792) break;
            ++repeated;
        }
        print_result("GINUX_FIXTURE: snapshot-repeated=", repeated);
        return 0;
    }
    case 'u': {
        struct { word flags, pidfd, child_tid, parent_tid, exit_signal, stack,
            stack_size, tls, set_tid, set_tid_size, cgroup; } args = {0};
        args.flags = 0x300000000UL; args.exit_signal = 17;
        args.cgroup = call3(2, (word)"/sys/fs/cgroup", 0x10000, 0);
        print_result("GINUX_FIXTURE: race-args=", (word)&args);
        long pid = call3(435, (word)&args, sizeof args, 0);
        if (pid == 0) return 7;
        int status = 0;
        print_result("GINUX_FIXTURE: race-child=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        print_result("GINUX_FIXTURE: race-caller-mutation=", args.flags == 0x8000000200000000UL);
        return 0;
    }
    case 'Q': {
        /* scripts/test-native-close-range-signal.py queues SIGUSR1 while
         * Ginux sets up the upper part of a close_range that spans the
         * protected descriptors. As on Linux the call is not interrupted:
         * it closes both sides, the caller keeps its arguments, and the
         * handler runs once, after the call. */
        struct { word handler, flags, restorer, mask; } action = {
            (word)close_range_handler, 0x04000000 /* SA_RESTORER */, (word)sigchld_restorer, 0};
        const word high = 1UL << 32;
        if (call4(13, 10, (word)&action, 0, 8) != 0) return 82;
        if (call3(72, fd, 0 /* F_DUPFD */, 239) != 239 || call3(72, fd, 0, 242) != 242
            || call3(72, fd, 0, 250) != 250 || call3(72, fd, 0, 300) != 300
            || call3(72, fd, 0, 301) != 301) return 83;
        word first = 3, last = 300, flags = high | 2 /* CLOSE_RANGE_UNSHARE */;
        long result;
        __asm__ volatile("syscall" : "=a"(result), "+D"(first), "+S"(last), "+d"(flags)
                         : "a"(436L)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: signal-close-range=", result);
        print_result("GINUX_FIXTURE: signal-close-range-arguments-kept=",
                     first == 3 && last == 300 && flags == (high | 2));
        print_result("GINUX_FIXTURE: signal-close-range-closed=",
                     call3(72, 239, 1 /* F_GETFD */, 0) == -9 && call3(72, 242, 1, 0) == -9
                     && call3(72, 250, 1, 0) == -9 && call3(72, 300, 1, 0) == -9
                     && call3(72, 301, 1, 0) == 0 && call3(72, 240, 1, 0) == 0
                     && call3(72, 241, 1, 0) == 0);
        print_result("GINUX_FIXTURE: signal-close-range-signals=", close_range_signals);
        print_result("GINUX_FIXTURE: signal-close-range-handler-250=", close_range_handler_250);
        print_result("GINUX_FIXTURE: signal-close-range-handler-fd-open=",
                     close_range_handler_fd >= 0
                     && call3(72, close_range_handler_fd, 1, 0) == 0);
        return 0;
    }
    case 'x': {
        /* scripts/test-native-clone-restart.py queues an ignored SIGUSR1
         * while the replayed clone3 runs; the kernel abandons that call with
         * ERESTARTNOINTR, which the caller must never observe. */
        struct { word flags, pidfd, child_tid, parent_tid, exit_signal, stack,
            stack_size, tls, set_tid, set_tid_size, cgroup; } args = {0};
        struct { word handler, flags, restorer, mask; } ignore = {1 /* SIG_IGN */, 0, 0, 0};
        args.exit_signal = 17;
        if (call4(13, 10, (word)&ignore, 0, 8) != 0) return 88;
        long pid = call3(435, (word)&args, sizeof args, 0);
        if (pid == 0) return 7;
        int status = 0;
        print_result("GINUX_FIXTURE: restart-clone3=", pid > 0 ? 1 : pid);
        print_result("GINUX_FIXTURE: restart-child=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        return 0;
    }
    case 'S': {
        /* scripts/test-native-replay-signal.py queues a SIGUSR1 with a
         * handler at a stage boundary of Ginux's private clone3 replay. */
        struct { word flags, pidfd, child_tid, parent_tid, exit_signal, stack,
            stack_size, tls, set_tid, set_tid_size, cgroup; } args = {0};
        struct { word handler, flags, restorer, mask; } action = {
            (word)replay_signal_handler, 0x04000004 /* SA_RESTORER | SA_SIGINFO */,
            (word)sigchld_restorer, 0};
        args.exit_signal = 17;
        if (call4(13, 10, (word)&action, 0, 8) != 0) return 88;
        print_result("GINUX_FIXTURE: replay-signal-context=", (word)replay_signal_context);
        long pid = call3(435, (word)&args, sizeof args, 0);
        if (pid == 0) return 7;
        int status = 0;
        print_result("GINUX_FIXTURE: replay-signal-clone3=", pid > 0 ? 1 : pid);
        print_result("GINUX_FIXTURE: replay-signal-child=", pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 1792);
        print_replay_signal((word)&args, sizeof args);
        return 0;
    }
    case 'V': {
        /* As 'S', for the shared-network sendto snapshot replay. */
        struct address { unsigned short family, port; unsigned address; char zero[8]; };
        static struct address allowed = {2, 0xa146, 0x0100007f, {0}};
        static char payload = 'x';
        char received = 0;
        struct { word handler, flags, restorer, mask; } action = {
            (word)replay_signal_handler, 0x04000004 /* SA_RESTORER | SA_SIGINFO */,
            (word)sigchld_restorer, 0};
        long receiver = call3(41, 2, 2, 0), sender = call3(41, 2, 2, 0);
        if (receiver < 0 || sender < 0 || call3(49, receiver, (word)&allowed, sizeof allowed) < 0)
            return 90;
        if (call4(13, 10, (word)&action, 0, 8) != 0) return 88;
        print_result("GINUX_FIXTURE: replay-signal-context=", (word)replay_signal_context);
        print_result("GINUX_FIXTURE: replay-signal-send=",
                     call6(44, sender, (word)&payload, 1, 0, (word)&allowed, sizeof allowed));
        print_result("GINUX_FIXTURE: replay-signal-recv=",
                     call6(45, receiver, (word)&received, 1, 0, 0, 0) == 1 && received == 'x');
        print_replay_signal(sender, (word)&payload);
        return 0;
    }
    case 'O': {
        /* Ginux replays sendmmsg as individual sendmsg calls. The first
         * zero-length stream message completes even when the send buffer is
         * full; a signal interrupts the second blocking message, so Linux
         * requires the completed count rather than EINTR. */
        struct local_address { unsigned short family; char path[108]; };
        struct iovec { void *base; word length; };
        struct message {
            void *name; unsigned name_length, name_padding;
            struct iovec *iov; word iov_count;
            void *control; word control_length;
            unsigned flags, flags_padding;
        };
        struct multimessage { struct message message; unsigned length, padding; };
        static struct local_address allowed = {1, "/tmp/sendmmsg-partial.sock"};
        static char fill[4096], payload = 'b';
        int send_buffer = 1024;
        struct iovec iov[2] = {{&payload, 0}, {&payload, 1}};
        struct multimessage batch[2] = {0};
        struct { word handler, flags, restorer, mask; } action = {
            (word)replay_signal_handler, 0x04000004 /* SA_RESTORER | SA_SIGINFO */,
            (word)sigchld_restorer, 0};
        long listener = call3(41, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
        long sender = call3(41, 1, 1, 0);
        if (listener < 0 || sender < 0
            || call5(54, sender, 1 /* SOL_SOCKET */, 7 /* SO_SNDBUF */,
                     (word)&send_buffer, sizeof send_buffer) < 0
            || call3(49, listener, (word)&allowed, sizeof allowed) < 0
            || call3(50, listener, 1, 0) < 0
            || call3(42, sender, (word)&allowed, sizeof allowed) < 0) return 95;
        long receiver = call3(43, listener, 0, 0);
        if (receiver < 0 || call3(72, sender, 4 /* F_SETFL */, 0x800 /* O_NONBLOCK */) < 0)
            return 96;
        long filled = 0;
        for (int attempt = 0; attempt < 1024; ++attempt) {
            long sent = call6(44, sender, (word)fill, sizeof fill, 0, 0, 0);
            if (sent == -11) break;
            if (sent <= 0) return 97;
            filled += sent;
        }
        if (filled == 0 || call3(72, sender, 4 /* F_SETFL */, 0) < 0
            || call4(13, 10, (word)&action, 0, 8) != 0) return 98;
        for (int at = 0; at < 2; ++at) {
            batch[at].message.iov = &iov[at];
            batch[at].message.iov_count = 1;
        }
        print_result("GINUX_FIXTURE: replay-signal-context=", (word)replay_signal_context);
        print_result("GINUX_FIXTURE: replay-signal-ready=", 1);
        print_result("GINUX_FIXTURE: replay-signal-sendmmsg-partial=",
                     call4(307, sender, (word)batch, 2, 0));
        print_replay_signal(sender, (word)batch);
        return 0;
    }
    case 'E': {
        /* A handled signal without SA_RESTART interrupts a blocked send. */
        replay_signal_blocking_send(0);
        return 0;
    }
    case 'H': {
        /* SA_RESTART restarts the blocked send after the handler returns. */
        replay_signal_blocking_send(1);
        return 0;
    }
    case '7': {
        /* fstat on a standard stream is the supervisor's virtual console
         * status only while the descriptor is tracked as the console (stdin
         * here); a pipe, or a closed descriptor, gets the kernel's answer.
         * The child reports in its exit status: 1 fstat(1) is a FIFO, 2 a
         * FIFO read end dup2'd over the console stdin is a FIFO, 4 fstat(1)
         * is EBADF after close(1). */
        word stat[18];
        print_result("GINUX_FIXTURE: console-stdin-virtual=",
                     call3(5, 0, (word)stat, 0) == 0 && ((unsigned)stat[3] & 0170000) == 0020000
                         && stat[5] == 0x500);
        print_result("GINUX_FIXTURE: stdout-pipe-fifo=",
                     call3(5, 1, (word)stat, 0) == 0 && ((unsigned)stat[3] & 0170000) == 0010000);
        /* readlink of /proc/self/fd/N names /dev/console only for the console. */
        char link[32];
        long length = call3(89, (word)"/proc/self/fd/0", (word)link, sizeof link);
        print_result("GINUX_FIXTURE: readlink-console=",
                     length == 12 && link[0] == '/' && link[5] == 'c' && link[11] == 'e');
        length = call3(89, (word)"/proc/self/fd/1", (word)link, sizeof link);
        print_result("GINUX_FIXTURE: readlink-pipe-not-console=",
                     !(length == 12 && link[0] == '/' && link[5] == 'c' && link[11] == 'e'));
        int pipe[2] = {-1, -1};
        if (call3(293, (word)pipe, 0x80000 /* O_CLOEXEC */, 0) != 0) return 82;
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) {
            long code = 0;
            if (call3(5, 1, (word)stat, 0) == 0 && ((unsigned)stat[3] & 0170000) == 0010000)
                code |= 1;
            if (call3(33, pipe[0], 0, 0) == 0 && call3(5, 0, (word)stat, 0) == 0
                && ((unsigned)stat[3] & 0170000) == 0010000)
                code |= 2;
            call3(3, 1, 0, 0);
            if (call3(5, 1, (word)stat, 0) == -9) code |= 4;
            call3(231, code, 0, 0);
        }
        int status = 0;
        long waited = call4(61, pid, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: child-std-streams=", waited == pid ? (status >> 8) & 0xff : -1);
        return 0;
    }
    case '&': {
        /* A thread is a task of its process: getpid answers the process id
         * from every thread, a pid argument naming the process is the
         * caller's own, and setpgid and setsid act for the whole process. */
        static volatile int identity_join, session_join;
        static const word idle_step[2] = {0, 100000000};
        static int idle;
        const word thread = 0x250f00; /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|CHILD_CLEARTID */
        word thread_stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        long main_pid = call3(39, 0, 0, 0);
        int status = 0, held[2] = {-1, -1};
        char byte;
        /* A child for the thread to move into its own group. It blocks in
         * one read until the parent closes the write end. */
        call3(293, (word)held, 0, 0);
        identity_fd = call3(2, (word)"/scenario", 0 /* O_RDONLY */, 0);
        identity_child = call3(57, 0, 0, 0);
        if (identity_child == 0) {
            call3(3, held[1], 0, 0);
            call3(0, held[0], (word)&byte, 1);
            call3(231, 0, 0, 0);
        }
        identity_join = 1;
        if (native_thread_run(thread, thread_stack + 16384, (word)&identity_join,
                              identity_thread) > 0)
            identity_join_thread(&identity_join);
        print_result("GINUX_FIXTURE: thread-getpid-equals-main=", identity_pid == main_pid);
        print_result("GINUX_FIXTURE: thread-gettid-differs=",
                     identity_tid > 0 && identity_tid != main_pid);
        print_result("GINUX_FIXTURE: thread-getpriority=", identity_priority);
        print_result("GINUX_FIXTURE: thread-prlimit=", identity_limit);
        print_result("GINUX_FIXTURE: thread-readlink-fd=", identity_link);
        print_result("GINUX_FIXTURE: thread-setpgid-child=", identity_setpgid);
        print_result("GINUX_FIXTURE: thread-setpgid-child-group=",
                     call3(121, identity_child, 0, 0) == identity_child);
        call3(3, held[1], 0, 0);
        call3(3, held[0], 0, 0);
        if (identity_child > 0) call4(61, identity_child, (word)&status, 0, 0);
        /* In a child process, a thread starts a session. */
        long session_child = call3(57, 0, 0, 0);
        if (session_child == 0) {
            long self = call3(39, 0, 0, 0);
            session_join = 1;
            if (native_thread_run(thread, thread_stack + 16384, (word)&session_join,
                                  session_thread) > 0)
                identity_join_thread(&session_join);
            print_result("GINUX_FIXTURE: thread-setsid=", session_result == self);
            print_result("GINUX_FIXTURE: thread-session=", session_id == self);
            print_result("GINUX_FIXTURE: main-session=", call3(124, 0, 0, 0) == self);
            call3(231, 0, 0, 0);
        }
        status = -1;
        print_result("GINUX_FIXTURE: setsid-child-exit=",
                     session_child > 0
                     && call4(61, session_child, (word)&status, 0, 0) == session_child
                     && status == 0);
        /* A child that has exited and is not yet reaped can still be moved
         * into its own group. EOF on the pipe comes as the child goes; the
         * short sleep is only there to let the supervisor see the exit. */
        int exited[2] = {-1, -1};
        call3(293, (word)exited, 0, 0);
        long zombie = call3(57, 0, 0, 0);
        if (zombie == 0) {
            call3(3, exited[0], 0, 0);
            call3(231, 0, 0, 0);
        }
        call3(3, exited[1], 0, 0);
        call3(0, exited[0], (word)&byte, 1);
        call6(202, (word)&idle, 0 /* FUTEX_WAIT */, 0, (word)idle_step, 0, 0);
        print_result("GINUX_FIXTURE: setpgid-exited-child=", call3(109, zombie, zombie, 0));
        call3(3, exited[0], 0, 0);
        if (zombie > 0) call4(61, zombie, (word)&status, 0, 0);
        return 0;
    }
#ifdef CLONE_SNAPSHOT_COLLISION
    case 'k': {
        struct { word flags, pidfd, child_tid, parent_tid, exit_signal, stack,
            stack_size, tls, set_tid, set_tid_size, cgroup; } args = {0};
        args.flags = 0x200000000UL; args.exit_signal = 17;
        args.cgroup = call3(2, (word)"/sys/fs/cgroup", 0x10000, 0);
        print_result("GINUX_FIXTURE: snapshot-collision=", call3(435, (word)&args, sizeof args, 0));
        print_result("GINUX_FIXTURE: collision-input=", args.flags == 0x200000000UL);
        const volatile unsigned char *page = (void *)0x600000000000UL;
        int intact = page[0] == 0x5a;
        for (int i = 1; i < 4096; ++i) if (page[i] != 0) intact = 0;
        print_result("GINUX_FIXTURE: collision-mapping=", intact);
        return 0;
    }
#endif
    case 'h': {
        /* PIDFD_GET_INFO (Linux 6.13) would report the child's host pid and
         * credentials; the 6.12 ABI personality has no such ioctl. */
        word info[8] = {1 /* PIDFD_INFO_PID */};
        int status = 0;
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) return 0;
        long pidfd = call3(434, pid, 0, 0);
        print_result("GINUX_FIXTURE: pidfd-open-ok=", pidfd >= 0);
        print_result("GINUX_FIXTURE: pidfd-info=", call3(16, pidfd, 0xc040ff0b, (word)info));
        print_result("GINUX_FIXTURE: pidfd-info-high=", call3(16, pidfd, 0xfeed0000c008ff0bUL, (word)info));
        print_result("GINUX_FIXTURE: pidfd-info-invalid=", call3(16, -1, 0xc080ff0b, 0));
        print_result("GINUX_FIXTURE: unrelated-ioctl=", call3(16, -1, 0x5401, 0));
        print_result("GINUX_FIXTURE: wait-ok=", call4(61, pid, (word)&status, 0, 0) == pid);
        return 0;
    }
    case 'm': {
        /* Children reaped by waitid release their process slots: more children
         * than the native process table holds, one at a time. A WNOWAIT peek
         * first must leave the child to be reaped. */
        struct { int signo, error, code, pad, pid, uid, status, rest[25]; } info = {0};
        long reaped = 0;
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) return 0;
        print_result("GINUX_FIXTURE: waitid-peek=", call5(247, 1, pid, (word)&info, 0x01000004, 0));
        print_result("GINUX_FIXTURE: waitid-after-peek=", call5(247, 1, pid, (word)&info, 4, 0));
        for (int round = 0; round < 200; ++round) {
            pid = call3(57, 0, 0, 0);
            if (pid == 0) return 0;
            if (pid < 0 || call5(247, 1, pid, (word)&info, 4, 0) != 0) break;
            ++reaped;
        }
        print_result("GINUX_FIXTURE: waitid-reaped=", reaped);
        return 0;
    }
    case 'n': {
        int status = 0, fds[2];
        struct { int signo, error, code, pad, pid, uid, status, rest[25]; } info = {0};
        if (call3(293, (word)fds, 0, 0) < 0) return 83;
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) { char go; call3(0, fds[0], (word)&go, 1); return 7; }
        print_result("GINUX_FIXTURE: null-nohang=", call5(247, 1, pid, 0, 5, 0));
        call3(1, fds[1], (word)"g", 1);
        word selected = pid;
        long result;
        register word r10 __asm__("r10") = 0x01000004;
        register word r8 __asm__("r8") = 0;
        __asm__ volatile("syscall" : "=a"(result), "+S"(selected)
                         : "a"(247L), "D"(1L), "d"(0L), "r"(r10), "r"(r8)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: null-peek=", result);
        print_result("GINUX_FIXTURE: null-selector-preserved=", selected == (word)pid);
        print_result("GINUX_FIXTURE: null-after-peek=", call5(247, 1, pid, 0, 4, 0));
        print_result("GINUX_FIXTURE: null-rewait=", call4(61, pid, (word)&status, 0, 0));
        pid = call3(57, 0, 0, 0);
        if (pid == 0) return 7;
        print_result("GINUX_FIXTURE: null-invalid-options=", call5(247, 1, pid, 0, 0x84, 0));
        print_result("GINUX_FIXTURE: null-rusage-fault=", call5(247, 1, pid, 0, 4, 1));
        print_result("GINUX_FIXTURE: fault-rewait=", call4(61, pid, (word)&status, 0, 0));
        long reaped = 0;
        for (int round = 0; round < 800; ++round) {
            pid = call3(57, 0, 0, 0);
            if (pid == 0) return 7;
            long pidfd = round % 3 == 2 ? call3(434, pid, 0, 0) : -1;
            long which = round % 3 == 0 ? 1 : round % 3 == 1 ? 0 : 3;
            long selected = which == 1 ? pid : which == 3 ? pidfd : 0;
            if (round % 20 == 0 && call5(247, which, selected, (word)&info, 0x01000004, 0) != 0) return 84;
            word usage[18] = {0};
            if (pid < 0 || call5(247, which, selected, 0, 4, (word)usage) != 0) break;
            if (pidfd >= 0) call3(3, pidfd, 0, 0);
            ++reaped;
        }
        print_result("GINUX_FIXTURE: null-reaped=", reaped);
        return 0;
    }
    case 'j': {
        /* Translated pid selectors: kill and pidfd_open leave the caller's
         * virtual pid in RDI, as the syscall ABI preserves it, and a wait4
         * that an SA_RESTART handler interrupts selects the same child when
         * the kernel restarts it. */
        struct kernel_sigaction {
            word handler, flags, restorer, mask;
        } action = {(word)restart_handler, 0x14000000 /* SA_RESTORER | SA_RESTART */,
                    (word)sigchld_restorer, 0};
        int fds[2], status = 0;
        long self = call3(39, 0, 0, 0), result;
        word selected = self;
        __asm__ volatile("syscall" : "=a"(result), "+D"(selected)
                         : "a"(62L), "S"(0L)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: kill-self=", result);
        print_result("GINUX_FIXTURE: kill-selector-preserved=", selected == (word)self);
        selected = self;
        __asm__ volatile("syscall" : "=a"(result), "+D"(selected)
                         : "a"(434L), "S"(0L)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: pidfd-open-ok=", result >= 0);
        print_result("GINUX_FIXTURE: pidfd-selector-preserved=", selected == (word)self);
        if (call4(293, (word)fds, 0, 0, 0) < 0) return 82;
        if (call4(13, 10, (word)&action, 0, 8) != 0) return 83;
        long slow = call3(57, 0, 0, 0);
        if (slow == 0) {
            char go;
            call3(0, fds[0], (word)&go, 1);
            return 7;
        }
        long helper = call3(57, 0, 0, 0);
        if (helper == 0) {
            /* Interrupt the parent's wait repeatedly before the slow child
             * may exit. */
            for (int round = 0; round < 20; ++round) {
                call3(7, 0, 0, 10);
                call3(62, self, 10, 0);
            }
            call3(1, fds[1], (word)"g", 1);
            return 0;
        }
        long waited = call4(61, slow, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: restarted-wait=", waited == slow);
        print_result("GINUX_FIXTURE: child-status=", (status >> 8) & 0xff);
        print_result("GINUX_FIXTURE: signal-handled=", restart_signals > 0);
        print_result("GINUX_FIXTURE: helper-wait=", call4(61, helper, (word)&status, 0, 0) == helper);
        return 0;
    }
    case '%': {
        /* Each timed call below is interrupted by a child's exit and
         * continues to its timeout: poll and clock_nanosleep return 0 and
         * the futex wait ETIMEDOUT; a poll interrupted twice still times
         * out. With a SIGCHLD handler the interrupted poll returns EINTR
         * instead, and restart_syscall right after it, like restart_syscall
         * on its own, stays unknown to the contract: ENOSYS. */
        static const word sleep_for[2] = {1, 0};
        static const word futex_timeout[2] = {1, 0};
        static int futex_word = 0;
        int fds[2] = {-1, -1}, status = 0;
        print_result("GINUX_FIXTURE: restart-bare=", call3(219, 0, 0, 0));
        if (call3(293, (word)fds, 0, 0) != 0) return 82;
        int pollfd[2] = {fds[0], 1 /* events POLLIN, revents 0 */};
        print_result("GINUX_FIXTURE: restart-poll=",
                     while_children_exit(1, 7, (word)pollfd, 1, 1000, 0));
        print_result("GINUX_FIXTURE: restart-clock-nanosleep=",
                     while_children_exit(1, 230, 1 /* CLOCK_MONOTONIC */, 0, (word)sleep_for, 0));
        print_result("GINUX_FIXTURE: restart-futex=",
                     while_children_exit(1, 202, (word)&futex_word, 128 /* FUTEX_WAIT_PRIVATE */,
                                         0, (word)futex_timeout));
        print_result("GINUX_FIXTURE: restart-poll-twice=",
                     while_children_exit(2, 7, (word)pollfd, 1, 1000, 0));
        struct { word handler, flags, restorer, mask; } action = {
            (word)restart_handler, 0x04000000 /* SA_RESTORER */, (word)sigchld_restorer, 0};
        print_result("GINUX_FIXTURE: restart-handler-installed=",
                     call4(13, 17 /* SIGCHLD */, (word)&action, 0, 8));
        /* restart_syscall right after the handled interruption, with no
         * other call between: the handler's rt_sigreturn ended any
         * continuation (Linux itself answers EINTR). */
        long child = call3(57, 0, 0, 0);
        if (child == 0) {
            static const word delay[2] = {0, 50000000};
            call4(230, 1 /* CLOCK_MONOTONIC */, 0, (word)delay, 0);
            call3(231, 0, 0, 0);
        }
        long handled_poll = call4(7, (word)pollfd, 1, 1000, 0);
        long handled_bare = call3(219, 0, 0, 0);
        call4(61, child, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: restart-handled-poll=", handled_poll);
        print_result("GINUX_FIXTURE: restart-handled-bare=", handled_bare);
        print_result("GINUX_FIXTURE: restart-handler-ran=", restart_signals > 0);
        return 0;
    }
    case 'e': {
        /* A receiver can consume SCM_CREDENTIALS after waitid has reaped the
         * short-lived sender. The queued identity must stay virtual. */
        struct iovec { void *base; word length; };
        struct message {
            void *name; unsigned name_length, name_padding;
            struct iovec *iov; word iov_count;
            void *control; word control_length;
            unsigned flags, flags_padding;
        };
        struct credentials { int pid; unsigned uid, gid; };
        struct control_header { word length; int level, type; };
        int fds[2] = {-1, -1}, enabled = 1;
        char payload = 0;
        word control[8] = {0};
        struct iovec iov = {&payload, 1};
        struct message message = {0, 0, 0, &iov, 1, control, sizeof control, 0, 0};
        struct { int signo, error, code, pad, pid, uid, status, rest[25]; } info = {0};
        if (call4(53, 1, 2, 0, (word)fds) < 0
            || call5(54, fds[0], 1, 16, (word)&enabled, sizeof enabled) < 0) return 85;
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) {
            call3(1, fds[1], (word)"x", 1);
            call3(231, 0, 0, 0);
            return 86;
        }
        long waited = call5(247, 1, pid, (word)&info, 4, 0);
        long received = call3(47, fds[0], (word)&message, 0);
        struct control_header *header = (void *)control;
        struct credentials *credentials = (void *)(header + 1);
        print_result("GINUX_FIXTURE: credential-wait=", waited);
        print_result("GINUX_FIXTURE: credential-recv=", received);
        print_result("GINUX_FIXTURE: credential-pid=",
                     header->length >= 28 && header->level == 1 && header->type == 2
                     && credentials->pid == pid);
        print_result("GINUX_FIXTURE: credential-uid=", credentials->uid == 0);
        print_result("GINUX_FIXTURE: credential-gid=", credentials->gid == 0);
        return 0;
    }
    case 'z': {
        word selected = 0xfeed000000000007UL;
        long result;
        register word r10 __asm__("r10") = 4;
        register word r8 __asm__("r8") = 0;
        __asm__ volatile("syscall" : "=a"(result), "+S"(selected)
                         : "a"(247L), "D"(1L), "d"(0L), "r"(r10), "r"(r8)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: denied-waitid=", result);
        print_result("GINUX_FIXTURE: denied-selector-preserved=", selected == 0xfeed000000000007UL);
        return 0;
    }
    case 'l': {
        /* mkdir in the virtual cgroup tree creates the interface files a
         * service manager attaches through, and stays inside the instance
         * root even through a symlink in the tree. */
        long made = call3(83, (word)"/sys/fs/cgroup/ginux-test.slice", 0755, 0);
        long procs = call4(257, (word)-100, (word)"/sys/fs/cgroup/ginux-test.slice/cgroup.procs",
                           1 /* O_WRONLY */, 0);
        print_result("GINUX_FIXTURE: mkdir=", made);
        print_result("GINUX_FIXTURE: procs-open-ok=", procs >= 0);
        print_result("GINUX_FIXTURE: procs-write=", procs >= 0 ? call3(1, procs, (word)"0\n", 2) : procs);
        print_result("GINUX_FIXTURE: mkdir-again=",
                     call3(83, (word)"/sys/fs/cgroup/ginux-test.slice", 0755, 0));
        print_result("GINUX_FIXTURE: mkdirat=",
                     call4(258, -100, (word)"/sys/fs/cgroup/at.slice", 0755, 0));
        long dir = call3(2, (word)"/sys/fs/cgroup/ginux-test.slice", 0x10000, 0);
        print_result("GINUX_FIXTURE: mkdirat-relative=",
                     call4(258, dir, (word)"child.slice", 0755, 0));
        print_result("GINUX_FIXTURE: events-open-ok=",
                     call3(2, (word)"/sys/fs/cgroup/ginux-test.slice/cgroup.events", 0, 0) >= 0);
        print_result("GINUX_FIXTURE: kill-open-ok=",
                     call3(2, (word)"/sys/fs/cgroup/ginux-test.slice/cgroup.kill", 1, 0) >= 0);
        print_result("GINUX_FIXTURE: mkdir-via-symlink=",
                     call3(83, (word)"/sys/fs/cgroup/escape/ginux-cgroup-escape-check", 0755, 0));
        return 0;
    }
    case 'L': {
        /* Console descriptor tracking follows the host descriptor table.
         * The exec at the end runs this scenario again with "after-exec". */
        const char *expected = "after-exec", *argument = stack[0] > 1 ? (const char *)stack[2] : "";
        while (*expected && *argument == *expected) ++argument, ++expected;
        if (*expected == 0 && *argument == 0) {
            /* After the exec below: the scenario descriptor reused the
             * number of the close-on-exec open of the console and is a plain
             * file, the close-on-exec copies 30-32, 36-37 and 42 are gone, and
             * 33-35 and 38 are still the console. */
            print_result("GINUX_FIXTURE: exec-reused-console=", tracked_as_console(fd));
            print_result("GINUX_FIXTURE: exec-write-reused=", call3(1, fd, (word)"L\n", 2));
            print_result("GINUX_FIXTURE: exec-dropped-console=",
                         tracked_as_console(30) + tracked_as_console(31) + tracked_as_console(32)
                         + tracked_as_console(36) + tracked_as_console(37) + tracked_as_console(42));
            print_result("GINUX_FIXTURE: exec-kept-console=",
                         tracked_as_console(33) + tracked_as_console(34) + tracked_as_console(35)
                         + tracked_as_console(38));
            return 0;
        }
        struct { word flags, pidfd, child_tid, parent_tid, exit_signal, stack,
            stack_size, tls, set_tid, set_tid_size, cgroup; } args = {0};
        int status = 0;
        /* The protected console descriptor survives close, which is only
         * emulated. */
        call3(3, 241, 0, 0);
        print_result("GINUX_FIXTURE: protected-close-console=", tracked_as_console(241));
        long console = call3(2, (word)"/dev/console", 1 /* O_WRONLY */, 0);
        print_result("GINUX_FIXTURE: console-open-ok=", console >= 0);
        /* The kernel reads a descriptor argument as 32 bits. */
        long high = call3(32, (1UL << 32) | (word)console, 0, 0);
        print_result("GINUX_FIXTURE: high-bits-dup-console=", tracked_as_console(high));
        call3(3, high, 0, 0);
        /* A CLONE_FILES child shares the table: its duplicate is the
         * parent's console descriptor too. */
        long pid = call5(56, 0x400 /* CLONE_FILES */ | 17, 0, 0, 0, 0);
        if (pid == 0) call3(231, call3(32, console, 0, 0), 0, 0);
        long shared = pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid ? (status >> 8) & 0xff : -1;
        print_result("GINUX_FIXTURE: shared-dup-console=", tracked_as_console(shared));
        /* A console descriptor it closes and reuses for a file is not. */
        long copy = call3(32, console, 0, 0);
        args.flags = 0x400; args.exit_signal = 17;
        pid = call3(435, (word)&args, sizeof args, 0);
        if (pid == 0) {
            call3(3, copy, 0, 0);
            call3(231, call3(2, (word)"/scenario", 0, 0) == copy, 0, 0);
        }
        print_result("GINUX_FIXTURE: shared-reuse-same-number=",
                     pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid && status == 256);
        print_result("GINUX_FIXTURE: shared-reuse-console=", tracked_as_console(copy));
        /* Without CLONE_FILES the child closes only its own copy. */
        long kept = call3(32, console, 0, 0);
        pid = call3(57, 0, 0, 0);
        if (pid == 0) call3(231, call3(3, kept, 0, 0), 0, 0);
        if (pid > 0) call4(61, pid, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: private-close-console=", tracked_as_console(kept));
        /* A thread shares the table as well, and its open of the console is
         * the latest open for the other threads too. */
        volatile long threaded = -1000, opened = -1000;
        word thread_stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        const word thread = 0x50f00; /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
        if (native_thread_call(thread, thread_stack + 16384, 32, console, 0, &threaded) > 0)
            while (threaded == -1000) call3(24, 0, 0, 0);
        print_result("GINUX_FIXTURE: thread-dup-console=", tracked_as_console(threaded));
        if (native_thread_call(thread, thread_stack + 16384, 2, (word)"/dev/console", 1,
                               &opened) > 0)
            while (opened == -1000) call3(24, 0, 0, 0);
        print_result("GINUX_FIXTURE: write-thread-open=", call3(1, opened, (word)"L\n", 2));
        /* dup2 and dup3 of a file over a console copy replace it. */
        call3(72, console, 0, 39);
        call3(33, fd, 39, 0);
        call3(72, console, 0, 40);
        call3(292, fd, 40, 0x80000);
        print_result("GINUX_FIXTURE: overwritten-console=",
                     tracked_as_console(39) + tracked_as_console(40));
        /* close_range without flags closes. */
        call3(72, console, 0, 41);
        call3(436, 41, 41, 0);
        print_result("GINUX_FIXTURE: closed-range-console=", tracked_as_console(41));
        call3(3, console, 0, 0);
        call3(3, shared, 0, 0);
        call3(3, copy, 0, 0);
        call3(3, kept, 0, 0);
        call3(3, threaded, 0, 0);
        call3(3, opened, 0, 0);
        /* Exec closes the close-on-exec descriptors, however they got the
         * flag, and keeps the rest. The open itself must give the kernel
         * descriptor the flag and leave the caller's arguments in place. */
        word path = (word)"/dev/console", flags = 1 | 0x80000 /* O_CLOEXEC */, mode = 0;
        __asm__ volatile("syscall" : "=a"(console), "+D"(path), "+S"(flags), "+d"(mode)
                         : "a"(2L)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: console-cloexec=", call3(72, console, 1 /* F_GETFD */, 0));
        print_result("GINUX_FIXTURE: open-arguments-kept=",
                     path == (word)"/dev/console" && flags == (1 | 0x80000) && mode == 0);
        call3(292, console, 30, 0x80000);
        call3(72, console, 1030 /* F_DUPFD_CLOEXEC */, 31);
        call3(72, call3(72, console, 0 /* F_DUPFD */, 32), 2 /* F_SETFD */, 1 /* FD_CLOEXEC */);
        call3(72, console, 0, 33);
        call3(33, console, 34, 0);
        call3(72, call3(72, console, 1030, 35), 2, 0);
        call3(16, call3(72, console, 0, 36), 0x5451 /* FIOCLEX */, 0);
        call3(72, console, 0, 37);
        call3(436, 37, 37, 4 /* CLOSE_RANGE_CLOEXEC */);
        print_result("GINUX_FIXTURE: cloexec-range-console=", tracked_as_console(37));
        call3(292, console, 38, 0x80000);
        call3(16, 38, 0x5450 /* FIONCLEX */, 0);
        call3(72, console, 1030, 42);
        call3(33, 42, 42, 0); /* dup2 onto itself keeps close-on-exec */
        word exec_argv[] = {(word)"/usr/bin/bash", (word)"after-exec", 0}, exec_env[] = {0};
        print_result("GINUX_FIXTURE: exec=",
                     call3(59, (word)"/usr/bin/bash", (word)exec_argv, (word)exec_env));
        return 0;
    }
    case 'F': {
        /* Pipe descriptor tracking follows the host descriptor table: a
         * pipe a CLONE_FILES child closes is closed for its creator too, a
         * file duplicated over a pipe end replaces it, a pipe end duplicated
         * onto itself stays one, and exec drops the
         * close-on-exec pipes. Many more pipes than are open at once run
         * through it. The exec at the end runs this scenario again with
         * "after-exec". */
        int fds[2] = {-1, -1};
        const char *expected = "after-exec", *argument = stack[0] > 1 ? (const char *)stack[2] : "";
        while (*expected && *argument == *expected) ++argument, ++expected;
        if (*expected == 0 && *argument == 0) {
            /* The scenario open reused the number of a close-on-exec pipe
             * end, and closing it is not a pipe close. */
            int kept[8];
            long made = 0;
            while (made < 8 && call3(293, (word)&kept[made], 0, 0) == 0) made += 2;
            print_result("GINUX_FIXTURE: exec-pipes=", made);
            for (long index = 0; index < made; ++index) call3(3, kept[index], 0, 0);
            print_result("GINUX_FIXTURE: exec-reused-close=", call3(3, fd, 0, 0));
            return 0;
        }
        int status = 0;
        long released = 0;
        for (int round = 0; round < 16; ++round) {
            if (call3(293, (word)fds, 0x80000 /* O_CLOEXEC */, 0) != 0) break;
            long pid = call5(56, 0x400 /* CLONE_FILES */ | 17, 0, 0, 0, 0);
            if (pid == 0) call3(231, call3(3, fds[0], 0, 0) | call3(3, fds[1], 0, 0), 0, 0);
            if (pid < 0 || call4(61, pid, (word)&status, 0, 0) != pid || status != 0
                || call3(72, fds[0], 1 /* F_GETFD */, 0) != -9
                || call3(72, fds[1], 1, 0) != -9) break;
            ++released;
        }
        print_result("GINUX_FIXTURE: shared-close-released=", released);
        if (call3(293, (word)fds, 0, 0) != 0) return 82;
        print_result("GINUX_FIXTURE: dup2-over-pipe=", call3(33, fd, fds[0], 0) == fds[0]);
        /* dup2 onto itself leaves the write end a pipe end. */
        print_result("GINUX_FIXTURE: dup2-self-pipe=", call3(33, fds[1], fds[1], 0) == fds[1]);
        call3(3, fds[0], 0, 0);
        call3(3, fds[1], 0, 0);
        for (int round = 0; round < 3; ++round)
            if (call3(293, (word)fds, 0x80000, 0) != 0) return 83;
        word exec_argv[] = {(word)"/usr/bin/bash", (word)"after-exec", 0}, exec_env[] = {0};
        print_result("GINUX_FIXTURE: exec=",
                     call3(59, (word)"/usr/bin/bash", (word)exec_argv, (word)exec_env));
        return 0;
    }
    case '8': {
        /* scripts/test-native-supervision.py denies writes below
         * /tmp/long-denied and makes six 100-byte directories below it and
         * below /tmp/long-allowed, so each path here is over 600 bytes. A
         * long write path, given whole or relative to a long cwd, is judged
         * by the write-deny list like a short one. */
        static char allowed[720], denied[720];
        char *const paths[2] = {allowed, denied};
        const char *const bases[2] = {"/tmp/long-allowed", "/tmp/long-denied"};
        word ends[2] = {0, 0};
        for (int which = 0; which < 2; ++which) {
            word at = 0;
            for (const char *base = bases[which]; *base; ++base) paths[which][at++] = *base;
            for (int level = 0; level < 6; ++level) {
                paths[which][at++] = '/';
                for (int count = 0; count < 100; ++count) paths[which][at++] = 'n';
            }
            paths[which][at] = 0;
            ends[which] = at;
        }
        for (const char *leaf = "/made"; *leaf; ++leaf) allowed[ends[0]++] = *leaf;
        print_result("GINUX_FIXTURE: long-mkdir=", call3(83, (word)allowed, 0700, 0));
        long cwd = call3(80, (word)allowed, 0, 0);
        for (const char *leaf = "/file"; *leaf; ++leaf) allowed[ends[0]++] = *leaf;
        for (const char *leaf = "/file"; *leaf; ++leaf) denied[ends[1]++] = *leaf;
        long file = call3(2, (word)allowed, 0x41 /* O_WRONLY|O_CREAT */, 0600);
        print_result("GINUX_FIXTURE: long-allowed-write=", file < 0 ? file : 1);
        print_result("GINUX_FIXTURE: long-denied-write=",
                     call3(2, (word)denied, 0x41, 0600));
        file = cwd < 0 ? cwd : call3(2, (word)"relative", 0x41, 0600);
        print_result("GINUX_FIXTURE: long-relative-write=", file < 0 ? file : 1);
        return 0;
    }
    case 'M': {
        /* stdout is a regular file whose conflicting host-process lock is
         * released after this test observes the sibling waiting. */
        struct {
            short type, whence;
            long start, length;
            int pid;
        } lock = {0 /* F_RDLCK */, 0 /* SEEK_SET */, 0, 1, 0};
        const word thread = 0x50f00; /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
        word first_stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        word second_stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        long console = call3(2, (word)"/dev/console", 1 /* O_WRONLY */, 0);
        long first = native_gated_fcntl(thread, first_stack + 16384, &lock);
        long second = native_gated_dup(thread, second_stack + 16384, console);
        print_result("GINUX_FIXTURE: barrier-threads=", first > 0 && second > 0);
        print_result("GINUX_FIXTURE: barrier-start=", 1);
        descriptor_mutation_start = 1;
        while (!descriptor_mutation_entered) __asm__ volatile("pause");
        /* Give the first thread time to reach the blocked host fcntl before
         * the sibling reaches its seccomp stop. */
        for (volatile word spin = 0; spin < 1000000; ++spin) __asm__ volatile("pause");
        descriptor_sibling_start = 1;
        while (!descriptor_sibling_entered) __asm__ volatile("pause");
        for (volatile word spin = 0; spin < 10000000; ++spin) __asm__ volatile("pause");
        print_result("GINUX_FIXTURE: sibling-deferred=", descriptor_sibling_result == -1000);
        while (descriptor_mutation_result == -1000 || descriptor_sibling_result == -1000)
            __asm__ volatile("pause");
        print_result("GINUX_FIXTURE: mutation-result=", descriptor_mutation_result);
        print_result("GINUX_FIXTURE: sibling-console=",
                     tracked_as_console(descriptor_sibling_result));
        return 0;
    }
    case 'G': {
        /* scripts/test-native-close-range-gap.py releases a CLONE_FILES
         * thread's dup2 into 260 while Ginux sets up the upper part of a
         * close_range from 3 to 300 and has Ginux take that dup2's stop
         * first. The two parts are one table mutation, so the dup2 runs
         * after the whole call and its 260 stays open. */
        const word thread = 0x50f00; /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
        word stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        long gate_fd = call3(2, (word)"/gap", 0 /* O_RDONLY */, 0);
        if (gate_fd < 0) return 84;
        long gate = call6(9, 0, 4096, 1 /* PROT_READ */, 1 /* MAP_SHARED */, gate_fd, 0);
        if (gate < 0 || call3(72, fd, 0 /* F_DUPFD */, 250) != 250
            || call3(72, fd, 0, 301) != 301) return 83;
        if (native_gap_dup2(thread, stack + 16384, (const volatile char *)gate, 301, 260) <= 0)
            return 85;
        while (!descriptor_gap_ready) __asm__ volatile("pause");
        long result = call3(436, 3, 300, 0);
        while (descriptor_gap_result == -1000) __asm__ volatile("pause");
        print_result("GINUX_FIXTURE: gap-close-range=", result);
        print_result("GINUX_FIXTURE: gap-dup2=", descriptor_gap_result);
        print_result("GINUX_FIXTURE: gap-closed=",
                     call3(72, 250, 1 /* F_GETFD */, 0) == -9 && call3(72, 301, 1, 0) == 0
                     && call3(72, 240, 1, 0) == 0 && call3(72, 241, 1, 0) == 0);
        print_result("GINUX_FIXTURE: gap-dup2-open=", call3(72, 260, 1, 0));
        return 0;
    }
    case 'P': {
        /* Nothing the workload calls closes, replaces or marks close-on-exec
         * the protected null and console descriptors, with descriptor
         * arguments read as the kernel reads them, as 32 bits. */
        const word high = 1UL << 32;
        int status = 0;
#define PROTECTED_STEP(name, number, a, b, c) \
        protected_step("GINUX_FIXTURE: " name "=", "GINUX_FIXTURE: " name "-intact=", 0, \
                       number, a, b, c)
#define PROTECTED_RANGE_STEP(name, a, b, c) \
        protected_step("GINUX_FIXTURE: " name "=", "GINUX_FIXTURE: " name "-intact=", \
                       (const char *const[]){"GINUX_FIXTURE: " name "-fd-239=", \
                                             "GINUX_FIXTURE: " name "-fd-242=", \
                                             "GINUX_FIXTURE: " name "-fd-250=", \
                                             "GINUX_FIXTURE: " name "-fd-300=", \
                                             "GINUX_FIXTURE: " name "-fd-301=", \
                                             "GINUX_FIXTURE: " name "-console-250="}, \
                       436, a, b, c)
        PROTECTED_STEP("close-high-console", 3, high | 241, 0, 0);
        PROTECTED_STEP("close-high-null", 3, high | 240, 0, 0);
        PROTECTED_STEP("dup2-console", 33, fd, 241, 0);
        PROTECTED_STEP("dup2-high-console", 33, fd, high | 241, 0);
        PROTECTED_STEP("dup2-console-self", 33, 241, 241, 0);
        PROTECTED_STEP("dup3-null", 292, fd, 240, 0x80000 /* O_CLOEXEC */);
        PROTECTED_STEP("dup3-high-console", 292, fd, high | 241, 0);
        /* As on Linux, a closed source fails first. */
        PROTECTED_STEP("dup2-closed-console", 33, 200, 241, 0);
        PROTECTED_STEP("dup3-closed-null", 292, 200, 240, 0);
        PROTECTED_STEP("setfd-console", 72, 241, 2 /* F_SETFD */, 1 /* FD_CLOEXEC */);
        PROTECTED_STEP("setfd-high-null", 72, high | 240, high | 2, 1);
        PROTECTED_STEP("fioclex-console", 16, 241, 0x5451 /* FIOCLEX */, 0);
        PROTECTED_STEP("fioclex-high-null", 16, high | 240, 0x5451, 0);
        PROTECTED_STEP("fionclex-console", 16, 241, 0x5450 /* FIONCLEX */, 0);
        PROTECTED_STEP("console-range", 436, 241, 241, 0);
        /* A range the kernel rejects closes nothing either. */
        PROTECTED_STEP("inverted-high-range", 436, 3, high | 2, 0);
        /* A range from a protected descriptor still closes, or marks, the
         * workload's descriptors above them. One from below that goes past
         * them closes, or marks, the workload's descriptors on both sides,
         * with any flags, from 239 to 242 and up to its last descriptor but
         * not past it; the console copy at 250 leaves Ginux's console view
         * when it is closed. */
        long console = call3(2, (word)"/dev/console", 1 /* O_WRONLY */, 0);
        print_result("GINUX_FIXTURE: fd-239=", call3(72, fd, 0 /* F_DUPFD */, 239));
        print_result("GINUX_FIXTURE: fd-242=", call3(72, fd, 0, 242));
        print_result("GINUX_FIXTURE: fd-250=", call3(33, console, 250, 0));
        print_result("GINUX_FIXTURE: console-250=", tracked_as_console(250));
        print_result("GINUX_FIXTURE: fd-300=", call3(72, fd, 0, 300));
        print_result("GINUX_FIXTURE: fd-301=", call3(72, fd, 0, 301));
        call3(3, console, 0, 0);
        PROTECTED_RANGE_STEP("cloexec-range", 3, ~0U, 4 /* CLOSE_RANGE_CLOEXEC */);
        PROTECTED_RANGE_STEP("high-range", high | 3, ~0U, 0);
        PROTECTED_RANGE_STEP("null-range", 240, 300, 0);
        PROTECTED_RANGE_STEP("null-cloexec-range", 240, 300, 4 /* CLOSE_RANGE_CLOEXEC */);
        PROTECTED_RANGE_STEP("unshare-range", 239, 300, 2 /* CLOSE_RANGE_UNSHARE */);
        PROTECTED_RANGE_STEP("span-range", 3, 300, 0);
        PROTECTED_RANGE_STEP("span-cloexec-range", 3, 300, 4);
        PROTECTED_RANGE_STEP("span-unshare-range", 3, 300, 2);
#undef PROTECTED_RANGE_STEP
#undef PROTECTED_STEP
        /* In a CLONE_FILES child a spanning range with CLOSE_RANGE_UNSHARE
         * closes the child's private copy on both sides of 240-241, and
         * this table's descriptors and console view stay as they were. */
        long sharer = call5(56, 0x400 /* CLONE_FILES */ | 17, 0, 0, 0, 0);
        if (sharer == 0) {
            long result = call3(436, 3, 300, 2 /* CLOSE_RANGE_UNSHARE */);
            call3(231, result == 0 && call3(72, 239, 1, 0) == -9 && call3(72, 242, 1, 0) == -9
                       && call3(72, 250, 1, 0) == -9 && call3(72, 300, 1, 0) == -9
                       && call3(72, 301, 1, 0) == 0 && !tracked_as_console(250)
                       && call3(72, 240, 1, 0) == 0 && call3(72, 241, 1, 0) == 0, 0, 0);
        }
        print_result("GINUX_FIXTURE: span-unshare-files=",
                     sharer > 0 && call4(61, sharer, (word)&status, 0, 0) == sharer
                     && status == 256 && call3(72, 239, 1, 0) == 0
                     && call3(72, 242, 1, 0) == 0 && call3(72, 250, 1, 0) == 0
                     && call3(72, 300, 1, 0) == 0 && call3(72, 301, 1, 0) == 0
                     && tracked_as_console(250));
        /* A range within them still gives a CLONE_FILES child a private
         * table: its open does not appear in this one. */
        long pid = call5(56, 0x400 /* CLONE_FILES */ | 17, 0, 0, 0, 0);
        if (pid == 0) {
            long result = call3(436, 241, 241, 2 /* CLOSE_RANGE_UNSHARE */);
            long opened = call3(2, (word)"/scenario", 0, 0);
            call3(231, result == 0 && call3(72, 241, 1, 0) == 0 ? opened : 255, 0, 0);
        }
        long opened = pid > 0 && call4(61, pid, (word)&status, 0, 0) == pid
                      ? (status >> 8) & 0xff : 255;
        print_result("GINUX_FIXTURE: unshare-console-range=",
                     opened < 255 && call3(72, opened, 1, 0) == -9);
        /* The caller keeps its arguments when Ginux changes the bounds the
         * kernel gets: 239-241 runs as 239-239, 240-241 as an empty range. */
        word first = 239, last = 241, flags = 0;
        long result;
        __asm__ volatile("syscall" : "=a"(result), "+D"(first), "+S"(last), "+d"(flags)
                         : "a"(436L)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: cut-range-arguments-kept=",
                     result == 0 && first == 239 && last == 241 && flags == 0);
        first = 240;
        __asm__ volatile("syscall" : "=a"(result), "+D"(first), "+S"(last), "+d"(flags)
                         : "a"(436L)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: protected-range-arguments-kept=",
                     result == 0 && first == 240 && last == 241 && flags == 0);
        /* 239-300 with CLOSE_RANGE_UNSHARE runs as 239-239 with it and
         * 242-300 without it; the caller sees its own arguments, high bits
         * included, the workload's 242 to 300 closed and 301 open. */
        first = 239;
        last = 300;
        flags = high | 2 /* CLOSE_RANGE_UNSHARE */;
        __asm__ volatile("syscall" : "=a"(result), "+D"(first), "+S"(last), "+d"(flags)
                         : "a"(436L)
                         : "rcx", "r11", "memory");
        print_result("GINUX_FIXTURE: span-range-arguments-kept=",
                     result == 0 && first == 239 && last == 300 && flags == (high | 2)
                     && call3(72, 242, 1, 0) == -9 && call3(72, 250, 1, 0) == -9
                     && call3(72, 300, 1, 0) == -9 && call3(72, 301, 1, 0) == 0
                     && !tracked_as_console(250) && call3(72, 240, 1, 0) == 0
                     && call3(72, 241, 1, 0) == 0);
        return 0;
    }
    case 'K': {
        /* console writes through a duplicate and through the vectored and
         * positional calls are console writes like write on the open itself. */
        print_result("GINUX_FIXTURE: stdin-console=", tracked_as_console(0));
        print_result("GINUX_FIXTURE: stdout-console=", tracked_as_console(1));
        print_result("GINUX_FIXTURE: stderr-console=", tracked_as_console(2));
        long console = call3(2, (word)"/dev/console", 1 /* O_WRONLY */, 0);
        long copy = call3(32, console, 0, 0);
        struct { const char *base; word length; } vector = {"K\n", 2};
        print_result("GINUX_FIXTURE: console-open-ok=", console >= 0);
        call3(33, console, 2, 0);
        print_result("GINUX_FIXTURE: stderr-after-dup-console=", tracked_as_console(2));
        print_result("GINUX_FIXTURE: write-stderr-console=", call3(1, 2, (word)"K\n", 2));
        print_result("GINUX_FIXTURE: write-duplicate=", call3(1, copy, (word)"K\n", 2));
        print_result("GINUX_FIXTURE: writev-console=", call3(20, console, (word)&vector, 1));
        print_result("GINUX_FIXTURE: pwrite-duplicate=", call4(18, copy, (word)"K\n", 2, 0));
        /* A number freed by close and reused is no longer the console. */
        call3(3, console, 0, 0);
        call3(3, copy, 0, 0);
        long reused = call3(2, (word)"/scenario", 0, 0);
        print_result("GINUX_FIXTURE: reused-same-number=", reused == console);
        print_result("GINUX_FIXTURE: write-reused=", call3(1, reused, (word)"K\n", 2));
        return 0;
    }
    case '^': {
        /* Threads are joined over a futex and never reaped by wait4, so more
         * of them one after another than the instance has task slots must
         * still run. A child process stays waitable afterwards. */
        static volatile int tid_cell;
        word thread_stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|CHILD_CLEARTID */
        const word thread = 0x250f00;
        long exits = 0;
        for (int at = 0; at < 200; ++at) {
            tid_cell = 1;
            if (native_thread_exit_spawn(thread, thread_stack + 16384, &tid_cell) <= 0) break;
            /* The cell clears once the kernel has finished with the thread. */
            while (tid_cell) call6(202, (word)&tid_cell, 0 /* FUTEX_WAIT */, 1, 0, 0, 0);
            ++exits;
        }
        print_result("GINUX_FIXTURE: thread-exits=", exits);
        int status = 0;
        long pid = call3(57, 0, 0, 0);
        if (pid == 0) call3(231, 7, 0, 0);
        long waited = pid > 0 ? call4(61, pid, (word)&status, 0, 0) : -1;
        print_result("GINUX_FIXTURE: thread-exit-child-status=",
                     waited == pid ? (status >> 8) & 0xff : -1);
        /* A task killed while its stop is deferred must not have that stop
         * replayed on its dead pid. A blocks in open on a FIFO and holds the
         * filesystem read lease; B's mkdir is deferred behind it. */
        static const word pause[2] = {0, 200000000};
        static int pause_word = 0;
        call3(133, (word)"/tmp/gate", 0010600, 0);
        long holder = call3(57, 0, 0, 0);
        if (holder == 0) call3(231, call3(2, (word)"/tmp/gate", 0, 0) < 0, 0, 0);
        /* Bounded sleeps stand in for knowing that A is blocked in its open
         * and B is waiting in its mkdir. */
        call6(202, (word)&pause_word, 128 /* FUTEX_WAIT_PRIVATE */, 0, (word)pause, 0, 0);
        long victim = call3(57, 0, 0, 0);
        if (victim == 0) call3(231, call3(83, (word)"/tmp/deferred", 0755, 0), 0, 0);
        call6(202, (word)&pause_word, 128, 0, (word)pause, 0, 0);
        call3(62, victim, 9, 0);
        waited = call4(61, victim, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: deferred-victim-signal=",
                     waited == victim ? status & 0x7f : -1);
        call3(2, (word)"/tmp/gate", 1 /* O_WRONLY */, 0);
        waited = call4(61, holder, (word)&status, 0, 0);
        print_result("GINUX_FIXTURE: deferred-holder-status=",
                     waited == holder ? (status >> 8) & 0xff : -1);
        return 0;
    }
    case '>': {
        /* A thread that is not its group's leader execs: Linux kills the
         * other threads and the new program goes on as the leader. A child
         * process does it first, so that its parent can give up waiting. The
         * exec runs this scenario again with "held" or "after-exec". */
        const char *argument = stack[0] > 1 ? (const char *)stack[2] : "";
        if (*argument == 'h') return 9;
        if (*argument == 'a') {
            char version[8];
            long self = call3(39, 0, 0, 0);
            print_result("GINUX_FIXTURE: thread-exec-pid=", self);
            print_result("GINUX_FIXTURE: thread-exec-tid=", call3(186, 0, 0, 0));
            print_result("GINUX_FIXTURE: thread-exec-ppid=", call3(110, 0, 0, 0));
            print_result("GINUX_FIXTURE: thread-exec-virtual-read=",
                         call3(0, 10001, (word)version, sizeof version));
            print_result("GINUX_FIXTURE: thread-exec-leader-virtual-read=",
                         call3(0, 10000, (word)version, sizeof version));
            /* The inherited virtual descriptor is listed under
             * /proc/self/fd and can be reached through it. */
            print_result("GINUX_FIXTURE: thread-exec-fd-link=",
                         call3(21, (word)"/proc/self/fd/10000", 0, 0));
            print_result("GINUX_FIXTURE: thread-exec-open=",
                         call3(2, (word)"/scenario", 0, 0) >= 0);
            print_result("GINUX_FIXTURE: thread-exec-mkdir=",
                         call3(83, (word)(self == 1 ? "/tmp/thread-exec-init"
                                                    : "/tmp/thread-exec-child"), 0755, 0));
            return self == 1 ? 0 : 7;
        }
        const word thread = 0x50f00; /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
        word stacks = call6(9, 0, 32768, 3, 0x22, -1, 0);
        static volatile long unused;

        long child = call3(57, 0, 0, 0);
        if (child == 0) {
            native_thread_call(thread, stacks + 16384, 202, (word)&thread_exec_idle,
                               0 /* FUTEX_WAIT */, &unused);
            print_result("GINUX_FIXTURE: thread-exec-idle=",
                         thread_exec_blocked(&thread_exec_idle));
            return thread_exec_from_thread(stacks + 32768, "after-exec");
        }
        long status = thread_exec_wait(child);
        print_result("GINUX_FIXTURE: thread-exec-child-status=", status);
        if (status != 7) return 1;

        /* The exec also ends a thread whose call waits in the supervisor: the
         * open of a FIFO holds the filesystem read lease and a mkdir is
         * deferred behind it. */
        call3(133, (word)"/tmp/thread-exec-gate", 0010600, 0);
        int ready_pipe[2] = {-1, -1};
        if (call3(293, (word)ready_pipe, 0, 0) < 0) return 96;
        long holder = call3(57, 0, 0, 0);
        if (holder == 0) {
            char mark = 'r';
            call3(3, ready_pipe[0], 0, 0);
            call3(1, ready_pipe[1], (word)&mark, 1);
            call3(3, ready_pipe[1], 0, 0);
            call3(231, call3(2, (word)"/tmp/thread-exec-gate", 0, 0) < 0, 0, 0);
        }
        char mark = 0;
        call3(3, ready_pipe[1], 0, 0);
        call3(0, ready_pipe[0], (word)&mark, 1);
        call3(3, ready_pipe[0], 0, 0);
        /* Give the holder time to enter its blocking FIFO open after signaling. */
        thread_exec_sleep(200);
        child = call3(57, 0, 0, 0);
        if (child == 0) {
            static volatile long mkdir_done;
            mkdir_done = 1;
            native_thread_call(thread, stacks + 16384, 83, (word)"/tmp/thread-exec-deferred",
                               0755, &mkdir_done);
            thread_exec_sleep(200);
            /* Fail the child if mkdir completed (0 or error) instead of being deferred. */
            if (mkdir_done != 1) return 97;
            return thread_exec_from_thread(stacks + 32768, "held");
        }
        status = thread_exec_wait(child);
        print_result("GINUX_FIXTURE: thread-exec-deferred-status=", status);
        if (status != 9) return 1;
        call3(2, (word)"/tmp/thread-exec-gate", 1 /* O_WRONLY */, 0);
        print_result("GINUX_FIXTURE: thread-exec-holder-status=", thread_exec_wait(holder));

        /* The same from the instance's first process. */
        return thread_exec_from_thread(stacks + 32768, "after-exec");
    }
    case '(': {
        /* Virtual kernel descriptors belong to the descriptor table:
         * /proc/self/fd reaches them, and a thread that leaves the shared
         * table with close_range(CLOSE_RANGE_UNSHARE) keeps a copy of them
         * and closes only its own. */
        long version = call3(2, (word)"/proc/version", 0, 0);
        print_result("GINUX_FIXTURE: table-virtual-open=", version);
        print_result("GINUX_FIXTURE: table-fd-link-access=",
                     call3(21, (word)"/proc/self/fd/10000", 0, 0));
        print_result("GINUX_FIXTURE: table-fd-link-open=",
                     call3(2, (word)"/proc/self/fd/10000", 0, 0) >= 0);
        word stack = call6(9, 0, 16384, 3, 0x22, -1, 0);
        const word thread = 0x50f00; /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
        char buffer[8];
        /* Unshares, closing nothing it holds: the copy still reads 10000. */
        table_unshare_first = 3;
        table_unshare_last = 3;
        table_unshare_done = 0;
        native_thread_entry(thread, stack + 16384, table_unshare_run);
        for (int at = 0; !table_unshare_done && at < 1000; ++at) thread_exec_sleep(10);
        print_result("GINUX_FIXTURE: table-unshare-close=", table_unshare_closed);
        print_result("GINUX_FIXTURE: table-unshare-copy-read=", table_unshare_read);
        /* A host cgroup.procs descriptor this thread opened (the path is too
         * long for the virtual tree) keeps its emulated writes when another
         * thread closes the same number in a table of its own. */
        long procs = call4(257, (word)-100, (word)TABLE_LONG_CGROUP_PROCS, 0 /* O_RDONLY */, 0);
        print_result("GINUX_FIXTURE: table-cgroup-open-ok=", procs >= 0);
        table_unshare_first = procs;
        table_unshare_last = procs;
        table_unshare_done = 0;
        native_thread_entry(thread, stack + 16384, table_unshare_run);
        for (int at = 0; !table_unshare_done && at < 1000; ++at) thread_exec_sleep(10);
        print_result("GINUX_FIXTURE: table-unshare-close=", table_unshare_closed);
        print_result("GINUX_FIXTURE: table-leader-read=",
                     call3(0, version, (word)buffer, sizeof buffer));
        print_result("GINUX_FIXTURE: table-leader-cgroup-write=",
                     call3(1, procs, (word)"0\n", 2));
        return 0;
    }
    case ')': {
        /* A close-on-exec cgroup.procs descriptor is closed by exec, so a
         * plain file that later takes its number is written for real. */
        const char *argument = stack[0] > 1 ? (const char *)stack[2] : "";
        if (*argument == 'a') {
            long file = call3(2, (word)"/tmp/cloexec-probe", 02 | 0100 /* O_RDWR|O_CREAT */, 0644);
            print_result("GINUX_FIXTURE: cloexec-probe-fd=", file);
            print_result("GINUX_FIXTURE: cloexec-probe-write=", call3(1, file, (word)"abc", 3));
            return 0;
        }
        /* The new program opens /scenario first. A close-on-exec filler
         * below the cgroup.procs descriptor gives it that number, so the
         * probe gets the cgroup.procs one. */
        call3(2, (word)"/scenario", 02000000 /* O_CLOEXEC */, 0);
        long procs = call4(257, (word)-100, (word)TABLE_LONG_CGROUP_PROCS,
                           02000000 /* O_CLOEXEC */, 0);
        print_result("GINUX_FIXTURE: cloexec-cgroup-fd=", procs);
        const char *argv[] = {"/usr/bin/bash", "after-exec", 0};
        call3(59, (word)argv[0], (word)argv, 0);
        return 1;
    }
    default:
        return 81;
    }
}

__asm__(".global _start\n"
        "_start:\n"
        "mov %rsp, %rdi\n"
        "and $-16, %rsp\n"
        "call native_fixture_main\n"
        "mov %rax, %rdi\n"
        "mov $231, %rax\n"
        "syscall\n");
