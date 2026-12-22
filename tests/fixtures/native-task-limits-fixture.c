/* Freestanding x86-64 workload for scripts/test-native-task-limits.py: creates
 * processes and threads until it is refused and prints one
 * `LIMITS: NAME=result` line for each step. */
typedef unsigned long word;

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
#define CALL(n, a, b, c) call6(n, (word)(a), (word)(b), (word)(c), 0, 0, 0)
enum { READ, WRITE, MMAP = 9, YIELD = 24, CLONE = 56, FORK, VFORK, WAIT = 61, KILL,
       EXIT_GROUP = 231, WAITID = 247, PIPE2 = 293, CLONE3 = 435 };
enum { MOST = 32, THREADS = 8, RACERS = 4, ROUNDS = 150 };

static int never[2];
static char unread;
static char stacks[THREADS][4096] __attribute__((aligned(16)));
/* Shared by the racing processes. */
static struct { int racing, raced, alive, most, cloning; } *shared;

static void report(const char *name, long value)
{
    char line[96];
    int at = 0;
    for (const char *from = "LIMITS: "; *from;) line[at++] = *from++;
    while (*name) line[at++] = *name++;
    line[at++] = '=';
    if (value < 0) { line[at++] = '-'; value = -value; }
    char digits[24];
    int count = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (count) line[at++] = digits[--count];
    line[at++] = '\n';
    CALL(WRITE, 1, line, at);
}

__attribute__((noreturn)) static void block(void)
{
    for (;;) CALL(READ, never[0], &unread, 1);
}

static void reap(long child)
{
    CALL(KILL, child, 9, 0);
    CALL(WAIT, child, 0, 0);
}

/* 0 when a child was made and has ended, otherwise the error. */
static long finished(long child)
{
    if (child == 0) CALL(EXIT_GROUP, 0, 0, 0);
    if (child < 0) return child;
    CALL(WAIT, child, 0, 0);
    return 0;
}

/* Forks and ends children again and again, and keeps the most that all racers
 * had at once. A child counts here for less time than it exists. */
__attribute__((noreturn)) static void racer(void)
{
    while (!__atomic_load_n(&shared->racing, __ATOMIC_ACQUIRE)) CALL(YIELD, 0, 0, 0);
    for (int round = 0; round < ROUNDS; ++round) {
        long child = CALL(FORK, 0, 0, 0);
        if (child == 0) block();
        if (child < 0) continue;
        int now = __atomic_add_fetch(&shared->alive, 1, __ATOMIC_ACQ_REL);
        int most = __atomic_load_n(&shared->most, __ATOMIC_ACQUIRE);
        while (now > most && !__atomic_compare_exchange_n(&shared->most, &most, now, 0,
                                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
        CALL(YIELD, 0, 0, 0);
        __atomic_fetch_sub(&shared->alive, 1, __ATOMIC_ACQ_REL);
        reap(child);
    }
    __atomic_fetch_add(&shared->raced, 1, __ATOMIC_ACQ_REL);
    block();
}

/* A thread that blocks. */
static long thread(int index)
{
    word *top = (word *)(stacks[index] + sizeof stacks[index]) - 2;
    *top = (word)block;
    long result;
    __asm__ volatile("syscall\n"
                     "test %%rax, %%rax\n"
                     "jnz 1f\n"
                     "pop %%rax\n"
                     "call *%%rax\n"
                     "1:\n"
                     : "=a"(result)
                     : "a"((long)CLONE), "D"(0x50f00L), "S"(top), "d"(0L)
                     : "rcx", "r11", "memory");
    return result;
}

/* The child ends before it can touch the stack it shares. */
static long vforked(void)
{
    long result;
    __asm__ volatile("syscall\n"
                     "test %%rax, %%rax\n"
                     "jnz 1f\n"
                     "mov $231, %%eax\n"
                     "xor %%edi, %%edi\n"
                     "syscall\n"
                     "1:\n"
                     : "=a"(result) : "a"((long)VFORK) : "rcx", "rdi", "r11", "memory");
    if (result > 0) CALL(WAIT, result, 0, 0);
    return result < 0 ? result : 0;
}

static void steps(void)
{
    long children[MOST], last = 0;
    int count = 0;
    while (count < MOST) {
        last = CALL(FORK, 0, 0, 0);
        if (last == 0) block();
        if (last < 0) break;
        children[count++] = last;
    }
    report("forks", count);
    report("fork-refusal", last < 0 ? last : 0);
    report("vfork-refusal", vforked());
    report("clone-refusal", finished(CALL(CLONE, 17, 0, 0)));
    /* clone3 with only an exit signal. */
    word arguments[8] = {0, 0, 0, 0, 17, 0, 0, 0};
    report("clone3-refusal", finished(CALL(CLONE3, arguments, sizeof arguments, 0)));

    /* Threads count against the thread limit only. */
    int threads = 0;
    last = 0;
    while (threads < THREADS && (last = thread(threads)) > 0) ++threads;
    report("threads", threads);
    report("thread-refusal", last < 0 ? last : 0);

    /* A child that has ended counts until it is waited for. */
    char info[128];
    CALL(KILL, children[0], 9, 0);
    call6(WAITID, 1, (word)children[0], (word)info, 4 | 0x1000000, 0, 0);
    report("zombie-refusal", finished(CALL(FORK, 0, 0, 0)));
    for (int at = 0; at < count; ++at) reap(children[at]);
    report("after-reaping", finished(CALL(FORK, 0, 0, 0)));
}

static void race(void)
{
    /* Processes: threads that share a descriptor table fork one at a time. */
    shared = (void *)call6(MMAP, 0, 4096, 3, 0x21, (word)-1, 0);
    for (int at = 0; at < RACERS; ++at)
        if (CALL(FORK, 0, 0, 0) == 0) racer();
    __atomic_store_n(&shared->racing, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&shared->raced, __ATOMIC_ACQUIRE) != RACERS) CALL(YIELD, 0, 0, 0);
    report("race-most", shared->most);
}

/* Creates threads that end at once, with clone and clone3 in turn. They never
 * use the stack they share. */
__attribute__((noreturn)) static void cloner(void)
{
    static int alive;
    const word flags = 0x250f00; /* a pthread-like thread, CLONE_CHILD_CLEARTID */
    word arguments[8] = {flags, 0, (word)&alive, 0, 0, 0, 0, 0};
    for (int round = 0;; ++round) {
        long result;
        register word r10 __asm__("r10") = (word)&alive;
        __atomic_store_n(&alive, 1, __ATOMIC_RELEASE);
        __asm__ volatile("syscall\n"
                         "test %%rax, %%rax\n"
                         "jnz 1f\n"
                         "mov $60, %%eax\n"
                         "xor %%edi, %%edi\n"
                         "syscall\n"
                         "1:\n"
                         : "=a"(result)
                         : "a"((long)(round & 1 ? CLONE3 : CLONE)),
                           "D"(round & 1 ? (word)arguments : flags),
                           "S"(round & 1 ? sizeof arguments : 0), "d"(0L), "r"(r10)
                         : "rcx", "r11", "memory");
        if (result < 0) { report("cloner-error", result); block(); }
        __atomic_fetch_add(&shared->cloning, 1, __ATOMIC_ACQ_REL);
        while (__atomic_load_n(&alive, __ATOMIC_ACQUIRE)) CALL(YIELD, 0, 0, 0);
    }
}

/* Forks into the last process place while other processes create threads,
 * which need no process place: no fork may be refused. */
static void fork_among_threads(void)
{
    int refused = 0;
    shared = (void *)call6(MMAP, 0, 4096, 3, 0x21, (word)-1, 0);
    for (int at = 0; at < RACERS; ++at)
        if (CALL(FORK, 0, 0, 0) == 0) cloner();
    while (__atomic_load_n(&shared->cloning, __ATOMIC_ACQUIRE) < 2 * RACERS) CALL(YIELD, 0, 0, 0);
    int before = __atomic_load_n(&shared->cloning, __ATOMIC_ACQUIRE);
    for (int round = 0; round < ROUNDS; ++round)
        if (finished(CALL(FORK, 0, 0, 0)) < 0) ++refused;
    report("threads-meanwhile", __atomic_load_n(&shared->cloning, __ATOMIC_ACQUIRE) > before);
    report("forks-refused", refused);
}

/* With one argument only the race runs, with two only the forks among threads. */
__attribute__((used)) int limits_main(long arguments)
{
    report("pipe", CALL(PIPE2, never, 0, 0));
    if (arguments > 2) fork_among_threads();
    else if (arguments > 1) race();
    else steps();
    report("done", 1);
    return 0;
}

__asm__(".global _start\n"
        "_start:\n"
        "mov (%rsp), %rdi\n"
        "and $-16, %rsp\n"
        "call limits_main\n"
        "mov %rax, %rdi\n"
        "mov $231, %rax\n"
        "syscall\n");
