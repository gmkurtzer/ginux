/* Freestanding x86-64 workload installed as /usr/bin/bash for the native
 * kill-at-stop regression (scripts/test-native-kill-at-stop.py).
 *
 * /scenario names a lane and a shape, as "<lane>-<shape>". Init starts one
 * victim of that shape. The victim's caller marks itself ready in the shared
 * /gate page, spins in userspace with no syscall until the outer test releases
 * it, makes the lane's one mediated call, and exits. The outer test holds
 * Ginux at a chosen ptrace request on the caller and kills the victim there.
 *
 * Lanes: entry (getppid), exit (exit), path (openat), unix (sendto on an
 * AF_UNIX datagram socket), clone3 (a fork-shaped clone3).
 * Shapes: process (a forked single-threaded child), thread (a second thread
 * of a forked child makes the call), vfork (a CLONE_VM|CLONE_VFORK child,
 * which shares init's address space while init stays blocked).
 *
 * Init then reaps every child, reports the victim's wait status, proves the
 * instance still mediates a path call, and lets the outer test inspect its
 * address space before it exits.
 *
 * "race-<any>" is the guest-triggered form, run without the outer test
 * holding Ginux: a forked child starts threads that loop in getppid and then
 * calls exit_group itself, so the kernel kills each thread wherever Ginux is
 * with it. */
typedef unsigned long word;

void *memset(void *destination, int value, word length)
{
    unsigned char *bytes = destination;
    for (word at = 0; at < length; ++at) bytes[at] = (unsigned char)value;
    return destination;
}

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

static void print_result(const char *label, long value)
{
    char line[96];
    word length = 0;
    while (label[length] && length < 64) {
        line[length] = label[length];
        ++length;
    }
    char digits[24];
    word count = 0;
    word magnitude = value < 0 ? (word)-value : (word)value;
    do {
        digits[count++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    if (value < 0) line[length++] = '-';
    while (count) line[length++] = digits[--count];
    line[length++] = '\n';
    call3(1, 1, (word)line, length);
}

/* Gate page cells. The outer test reads and writes them through the file. */
enum { RELEASE, READY, REAPED, INSPECTED };
static volatile unsigned char *gate;
static char lane;
static long unix_socket = -1;
static volatile int thread_cell;
static char child_stack[65536] __attribute__((aligned(16)));

/* Bounded userspace wait with no syscall, so a broken run fails rather than
 * hanging the outer test forever. */
static void wait_for(volatile unsigned char *cell)
{
    for (long spins = 0; *cell == 0 && spins < 4000000000L; ++spins)
        __asm__ volatile("pause");
}

/* A fork-shaped clone3 whose child exits at once without returning. */
long kill_at_stop_clone3(void *args, word size);
__asm__(".global kill_at_stop_clone3\n"
        "kill_at_stop_clone3:\n"
        "mov $435, %rax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "xor %edi, %edi\n"
        "mov $231, %eax\n"
        "syscall\n"
        "ud2\n"
        "1: ret\n");

/* clone(flags, stack, 0, child_tid, 0). The child runs kill_at_stop_entry on
 * the given stack, then exits its own task with exit(0). */
void kill_at_stop_caller(void);
void (*kill_at_stop_entry)(void) = kill_at_stop_caller;
long kill_at_stop_spawn(word flags, word stack, volatile int *child_tid);
__asm__(".global kill_at_stop_spawn\n"
        "kill_at_stop_spawn:\n"
        "mov %rdx, %r10\n"
        "xor %edx, %edx\n"
        "xor %r8d, %r8d\n"
        "mov $56, %eax\n"
        "syscall\n"
        "test %rax, %rax\n"
        "jnz 1f\n"
        "call *kill_at_stop_entry(%rip)\n"
        "mov $60, %eax\n"
        "xor %edi, %edi\n"
        "syscall\n"
        "ud2\n"
        "1: ret\n");

void kill_at_stop_caller(void)
{
    if (lane == 'u') unix_socket = call3(41, 1 /* AF_UNIX */, 2 /* SOCK_DGRAM */, 0);
    gate[READY] = 1;
    wait_for(&gate[RELEASE]);
    switch (lane) {
    case 'e': /* entry */
        call3(110, 0, 0, 0);
        break;
    case 'x': /* exit */
        call3(60, 0, 0, 0);
        break;
    case 'p': { /* path */
        long fd = call4(257, (word)-100, (word)"/kill-at-stop-target", 0, 0);
        if (fd >= 0) call3(3, fd, 0, 0);
        break;
    }
    case 'u': { /* unix */
        static struct { unsigned short family; char path[108]; } destination = {
            1, "/tmp/kill-at-stop.sock"};
        call6(44, unix_socket, (word)"x", 1, 0, (word)&destination, sizeof destination);
        break;
    }
    case 'c': { /* clone3 */
        struct {
            word flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
        } args = {0};
        int status = 0;
        args.exit_signal = 17;
        long pid = kill_at_stop_clone3(&args, sizeof args);
        if (pid > 0) call4(61, pid, (word)&status, 0, 0);
        break;
    }
    }
}

static char race_stacks[4][16384] __attribute__((aligned(16)));

static void kill_at_stop_race_loop(void)
{
    for (;;) call3(110, 0, 0, 0);
}

/* The forked child of the race scenario: its threads loop in a mediated call
 * while it ends the whole group. */
static void race(void)
{
    kill_at_stop_entry = kill_at_stop_race_loop;
    for (int at = 0; at < 4; ++at)
        kill_at_stop_spawn(0x50f00 /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */,
                           (word)(race_stacks[at] + sizeof race_stacks[at]), 0);
    for (long spins = 0; spins < 2000000; ++spins) __asm__ volatile("pause");
    call3(231, 0, 0, 0);
}

static int parse_scenario(char *shape)
{
    char scenario[32] = {0};
    long fd = call3(2, (word)"/scenario", 0, 0);
    if (fd < 0 || call3(0, fd, (word)scenario, sizeof scenario - 1) <= 0) return 0;
    call3(3, fd, 0, 0);
    word dash = 0;
    while (scenario[dash] && scenario[dash] != '-') ++dash;
    if (scenario[dash] != '-') return 0;
    lane = scenario[0] == 'e' && scenario[1] == 'x' ? 'x' : scenario[0];
    *shape = scenario[dash + 1];
    return 1;
}

int kill_at_stop_main(void)
{
    char shape = 0;
    if (!parse_scenario(&shape)) return 80;
    if (lane == 'r') {
        int status = 0;
        long child = call3(57, 0, 0, 0);
        if (child == 0) race();
        if (child <= 0 || call4(61, child, (word)&status, 0, 0) != child) return 86;
        print_result("GINUX_FIXTURE: race-status=", status);
        return 0;
    }
    long gate_fd = call3(2, (word)"/gate", 2 /* O_RDWR */, 0);
    if (gate_fd < 0) return 81;
    long mapped = call6(9, 0, 4096, 3 /* PROT_READ|PROT_WRITE */, 1 /* MAP_SHARED */,
                        gate_fd, 0);
    if (mapped < 0 && mapped > -4096) return 82;
    gate = (volatile unsigned char *)mapped;
    call3(3, gate_fd, 0, 0);

    long victim;
    if (shape == 'p') {
        victim = call3(57, 0, 0, 0);
        if (victim == 0) {
            kill_at_stop_caller();
            call3(231, 0, 0, 0);
        }
    } else if (shape == 't') {
        victim = call3(57, 0, 0, 0);
        if (victim == 0) {
            /* The leader waits for the calling thread, then ends the group. */
            thread_cell = 1;
            const word thread = 0x50f00 /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
                                | 0x200000 /* CHILD_CLEARTID */;
            if (kill_at_stop_spawn(thread, (word)(child_stack + sizeof child_stack),
                                   &thread_cell) <= 0)
                call3(231, 84, 0, 0);
            for (long spins = 0; thread_cell != 0 && spins < 4000000000L; ++spins)
                __asm__ volatile("pause");
            call3(231, 0, 0, 0);
        }
    } else if (shape == 'v') {
        /* Init stays blocked in clone until the child exits or dies. */
        victim = kill_at_stop_spawn(0x4111 /* VM|VFORK|SIGCHLD */,
                                    (word)(child_stack + sizeof child_stack), 0);
    } else {
        return 83;
    }
    if (victim <= 0) return 85;

    int status = 0, victim_status = -1;
    for (;;) {
        long reaped = call4(61, (word)-1, (word)&status, 0, 0);
        if (reaped < 0) break;
        if (reaped == victim) victim_status = status;
    }
    print_result("GINUX_FIXTURE: victim-status=", victim_status);
    long fd = call4(257, (word)-100, (word)"/kill-at-stop-target", 0, 0);
    print_result("GINUX_FIXTURE: survivor-open=", fd >= 0);
    if (fd >= 0) call3(3, fd, 0, 0);
    gate[REAPED] = 1;
    wait_for(&gate[INSPECTED]);
    print_result("GINUX_FIXTURE: inspected=", gate[INSPECTED]);
    return 0;
}

__asm__(".global _start\n"
        "_start:\n"
        "and $-16, %rsp\n"
        "call kill_at_stop_main\n"
        "mov %rax, %rdi\n"
        "mov $231, %rax\n"
        "syscall\n");
