use core::cell::UnsafeCell;
use core::cmp;
#[cfg(any(not(test), target_os = "linux"))]
use core::ffi::c_char;
use core::ffi::{c_int, c_void};
use core::ptr;
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicU64, AtomicUsize, Ordering};

const DEFAULT_ALIGNMENT: usize = 16;
const MAX_ALIGNMENT: usize = 2 * 1024 * 1024;
const ARENA_BYTES: usize = 1024 * 1024;
const ARENA_SHARDS: usize = 16;
const OWNER_SHARDS: usize = 12;
const OWNER_UNOWNED: usize = 0;
const OWNER_SHARED: usize = usize::MAX;
const BITMAP_WORDS: usize = ARENA_BYTES / 16 / 64;
const REMOTE_MASK_WORDS: usize = BITMAP_WORDS / 64;
const LOCAL_CACHE_CAP: usize = 64;
const OWNER_SCAN_BEFORE_DRAIN: usize = 8;
const DIRECTORY_ENTRIES: usize = 2048;
const DIRECTORY_SHIFT: usize = 20;
const DIRECTORY_VALUE_BITS: usize = 12;
const DIRECTORY_VALUE_MASK: usize = (1 << DIRECTORY_VALUE_BITS) - 1;
const THREAD_SHARD_TABLE: usize = 64;
const THREAD_SHARD_FAST_TABLE: usize = 256;
const THREAD_SHARD_VALUE_MASK: usize = 0x1f;
const GUARDED_SHARD_SLOTS: usize = 512;
const GUARDED_SLOT_MASK: usize = GUARDED_SHARD_SLOTS - 1;
const GUARDED_CACHE_CAP: usize = 32;
const GUARDED_CACHE_MAX_ITEM: usize = 1024 * 1024;
const GUARDED_CACHE_MAX_BYTES: usize = 8 * 1024 * 1024;
const LOCK_FORK_CHECK_SPINS: usize = 64;
const SIZE_CLASS_SLOTS: usize = 16;
const ARENA_SLOTS: usize = ARENA_SHARDS * SIZE_CLASS_SLOTS;
const SIZE_CLASSES: [usize; 13] = [
    16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16_384, 32_768, 65_536,
];

struct LocalCache {
    slots: [u16; LOCAL_CACHE_CAP],
}

impl LocalCache {
    const fn new() -> Self {
        Self {
            slots: [0; LOCAL_CACHE_CAP],
        }
    }
}

// 256 bytes per (shard, class): payload, claimed_bytes, cache_count, cursor,
// and cache.slots[0..15] live on the first 64-byte cache line. Completely
// isolated from `ARENA_OWNER` and `ARENA_REMOTE_META` so remote frees never
// invalidate the owner's cache lines. All 16 class slots of one shard fit in
// 4 KiB (1 TLB page).
#[repr(C, align(256))]
struct ArenaHot {
    payload: AtomicUsize,
    claimed_bytes: AtomicUsize,
    cache_count: AtomicUsize,
    cursor: AtomicUsize,
    local_cache: UnsafeCell<LocalCache>,
}

// SAFETY: `local_cache` is accessed exclusively by the single thread whose
// unique thread identity matches `ARENA_OWNER[id]` (which transitions
// `0 -> tp` once and never changes afterward). All other fields are atomic.
unsafe impl Sync for ArenaHot {}

impl ArenaHot {
    const fn new() -> Self {
        Self {
            payload: AtomicUsize::new(0),
            claimed_bytes: AtomicUsize::new(0),
            cache_count: AtomicUsize::new(0),
            cursor: AtomicUsize::new(0),
            local_cache: UnsafeCell::new(LocalCache::new()),
        }
    }
}

#[repr(align(64))]
struct RemoteHot {
    reserved_bytes: AtomicUsize,
    has_ever: AtomicBool,
    word_mask: [AtomicU64; REMOTE_MASK_WORDS],
}

impl RemoteHot {
    const fn new() -> Self {
        Self {
            reserved_bytes: AtomicUsize::new(0),
            has_ever: AtomicBool::new(false),
            word_mask: [const { AtomicU64::new(0) }; REMOTE_MASK_WORDS],
        }
    }
}

#[repr(C)]
struct ThreadShardEntry {
    key: AtomicUsize,
    value: AtomicUsize,
}

impl ThreadShardEntry {
    const fn new() -> Self {
        Self {
            key: AtomicUsize::new(0),
            value: AtomicUsize::new(0),
        }
    }
}

// Read-only after arena initialization: stays shared in L1 across all cores
// so remote frees never false-share with `ARENA_HOT`.
static ARENA_OWNER: [AtomicUsize; ARENA_SLOTS] =
    [const { AtomicUsize::new(OWNER_UNOWNED) }; ARENA_SLOTS];
// Indexed by `(shard << 4) | class_index` (power-of-two 256-byte stride).
static ARENA_HOT: [ArenaHot; ARENA_SLOTS] = [const { ArenaHot::new() }; ARENA_SLOTS];
static ARENA_REMOTE_META: [RemoteHot; ARENA_SLOTS] = [const { RemoteHot::new() }; ARENA_SLOTS];
// Power-of-two 8 KiB stride per arena (shift `id << 13`, zero IMUL).
static ARENA_LIVE: [[AtomicU64; BITMAP_WORDS]; ARENA_SLOTS] =
    [const { [const { AtomicU64::new(0) }; BITMAP_WORDS] }; ARENA_SLOTS];
static ARENA_REMOTE_FREED: [[AtomicU64; BITMAP_WORDS]; ARENA_SLOTS] =
    [const { [const { AtomicU64::new(0) }; BITMAP_WORDS] }; ARENA_SLOTS];

// Packed entries: ((key + 1) << DIRECTORY_VALUE_BITS) | (arena_id + 1).
// Every slab arena payload is aligned to ARENA_BYTES (1 MiB), so each arena
// owns exactly one key and `payload = address & !(ARENA_BYTES - 1)`.
static DIRECTORY: [AtomicUsize; DIRECTORY_ENTRIES] =
    [const { AtomicUsize::new(0) }; DIRECTORY_ENTRIES];
static ANY_REMOTE_FREE: AtomicBool = AtomicBool::new(false);
// Write-once fast single-load cache for aligned thread pointers:
// stores `tp | (shard + 1)`. Never overwritten to prevent collision ping-pong.
static THREAD_SHARD_FAST: [AtomicUsize; THREAD_SHARD_FAST_TABLE] =
    [const { AtomicUsize::new(0) }; THREAD_SHARD_FAST_TABLE];
static THREAD_SHARDS: [ThreadShardEntry; THREAD_SHARD_TABLE] =
    [const { ThreadShardEntry::new() }; THREAD_SHARD_TABLE];
static NEXT_THREAD_SHARD: AtomicUsize = AtomicUsize::new(0);

#[inline(always)]
fn arena_id(shard: usize, class_index: usize) -> usize {
    (shard << 4) | class_index
}

// Spreads word 0 of the 13 size classes across distinct L1d cache sets
// (8 u64s = 64 bytes per class) while remaining a bijection inside [0, BITMAP_WORDS).
#[inline(always)]
fn live_word_index(id: usize, word: usize) -> usize {
    (word + ((id & 0xf) << 3)) & (BITMAP_WORDS - 1)
}

#[derive(Clone, Copy)]
struct SlotMeta {
    mapping: usize,
    data_len: usize,
    requested: usize,
    // Low 6 bits store alignment.trailing_zeros(); upper 58 bits store non-zero generation.
    gen_and_align: u64,
}

impl SlotMeta {
    const EMPTY: Self = Self {
        mapping: 0,
        data_len: 0,
        requested: 0,
        gen_and_align: 0,
    };

    #[inline(always)]
    fn pack(generation: u64, alignment: usize) -> u64 {
        (generation << 6) | (alignment.trailing_zeros() as u64 & 0x3f)
    }

    #[inline(always)]
    fn generation(self) -> u64 {
        self.gen_and_align >> 6
    }

    #[inline(always)]
    fn alignment(self) -> usize {
        1usize << (self.gen_and_align & 0x3f)
    }
}

#[derive(Clone, Copy)]
struct CachedMapping {
    mapping: usize,
    data_len: usize,
    user: usize,
}

impl CachedMapping {
    const EMPTY: Self = Self {
        mapping: 0,
        data_len: 0,
        user: 0,
    };
}

struct GuardedShardInner {
    generation: u64,
    cache_len: usize,
    cached_bytes: usize,
    cache: [CachedMapping; GUARDED_CACHE_CAP],
    // Open-addressed hash table with backward-shift deletion (0 = empty).
    slot_users: [usize; GUARDED_SHARD_SLOTS],
    slot_meta: [SlotMeta; GUARDED_SHARD_SLOTS],
}

impl GuardedShardInner {
    const fn new() -> Self {
        Self {
            generation: 1,
            cache_len: 0,
            cached_bytes: 0,
            cache: [CachedMapping::EMPTY; GUARDED_CACHE_CAP],
            slot_users: [0; GUARDED_SHARD_SLOTS],
            slot_meta: [SlotMeta::EMPTY; GUARDED_SHARD_SLOTS],
        }
    }

    #[inline(always)]
    fn hash_slot(user: usize) -> usize {
        ((user >> 4).wrapping_mul(0x9e37_79b9_7f4a_7c15) >> (usize::BITS as usize - 9))
            & GUARDED_SLOT_MASK
    }

    #[inline(always)]
    fn find_slot_index(&self, user: usize) -> Option<usize> {
        let mut pos = Self::hash_slot(user);
        for _ in 0..GUARDED_SHARD_SLOTS {
            let stored = self.slot_users[pos];
            if stored == user {
                return Some(pos);
            }
            if stored == 0 {
                return None;
            }
            pos = (pos + 1) & GUARDED_SLOT_MASK;
        }
        None
    }

    #[inline(always)]
    fn insert_slot(&mut self, user: usize, meta: SlotMeta, active: usize) -> bool {
        if active >= (GUARDED_SHARD_SLOTS * 3) / 4 {
            return false;
        }
        let mut pos = Self::hash_slot(user);
        for _ in 0..GUARDED_SHARD_SLOTS {
            if self.slot_users[pos] == 0 {
                self.slot_users[pos] = user;
                self.slot_meta[pos] = meta;
                return true;
            }
            pos = (pos + 1) & GUARDED_SLOT_MASK;
        }
        false
    }

    #[inline(always)]
    fn remove_slot_at(&mut self, idx: usize) -> SlotMeta {
        let removed = self.slot_meta[idx];
        let mut hole = idx;
        let mut curr = (idx + 1) & GUARDED_SLOT_MASK;
        loop {
            let key = self.slot_users[curr];
            if key == 0 {
                self.slot_users[hole] = 0;
                return removed;
            }
            let home = Self::hash_slot(key);
            let dist_curr = curr.wrapping_sub(home) & GUARDED_SLOT_MASK;
            let dist_hole = hole.wrapping_sub(home) & GUARDED_SLOT_MASK;
            if dist_hole < dist_curr {
                self.slot_users[hole] = key;
                self.slot_meta[hole] = self.slot_meta[curr];
                hole = curr;
            }
            curr = (curr + 1) & GUARDED_SLOT_MASK;
        }
    }

    #[inline(always)]
    fn pop_cached(&mut self, data_len: usize) -> Option<CachedMapping> {
        for i in (0..self.cache_len).rev() {
            if self.cache[i].data_len == data_len {
                let entry = self.cache[i];
                self.cache_len -= 1;
                self.cache[i] = self.cache[self.cache_len];
                self.cached_bytes = self.cached_bytes.saturating_sub(entry.data_len);
                return Some(entry);
            }
        }
        None
    }

    #[inline(always)]
    fn push_cached(&mut self, entry: CachedMapping) -> bool {
        if entry.data_len > GUARDED_CACHE_MAX_ITEM
            || self.cache_len >= GUARDED_CACHE_CAP
            || self.cached_bytes.saturating_add(entry.data_len) > GUARDED_CACHE_MAX_BYTES
        {
            return false;
        }
        self.cache[self.cache_len] = entry;
        self.cache_len += 1;
        self.cached_bytes += entry.data_len;
        true
    }
}

#[repr(align(64))]
struct GuardedShard {
    // 0 = unlocked; non-zero = owning process ID published atomically on acquisition.
    owner_pid: AtomicI32,
    active_count: AtomicUsize,
    live_bytes: AtomicUsize,
    _pad: [usize; 5],
    inner: UnsafeCell<GuardedShardInner>,
}

// SAFETY: every access to `inner` is serialized by `self.owner_pid`.
unsafe impl Sync for GuardedShard {}

impl GuardedShard {
    const fn new() -> Self {
        Self {
            owner_pid: AtomicI32::new(0),
            active_count: AtomicUsize::new(0),
            live_bytes: AtomicUsize::new(0),
            _pad: [0; 5],
            inner: UnsafeCell::new(GuardedShardInner::new()),
        }
    }

    #[inline(always)]
    fn lock(&self) -> ShardGuard<'_> {
        let pid = fast_pid();
        if self
            .owner_pid
            .compare_exchange_weak(0, pid, Ordering::AcqRel, Ordering::Relaxed)
            .is_ok()
        {
            return ShardGuard { shard: self };
        }
        self.lock_slow()
    }

    #[cold]
    fn lock_slow(&self) -> ShardGuard<'_> {
        let mut spins = 0usize;
        let mut pid = fast_pid();
        loop {
            if self
                .owner_pid
                .compare_exchange_weak(0, pid, Ordering::AcqRel, Ordering::Relaxed)
                .is_ok()
            {
                return ShardGuard { shard: self };
            }
            spins += 1;
            if spins >= LOCK_FORK_CHECK_SPINS {
                // Query the live OS PID on contention so even a fork that
                // bypassed libc::fork()/pthread_atfork recovers cleanly.
                pid = current_pid();
                CACHED_PID.store(pid, Ordering::Release);
                let recorded = self.owner_pid.load(Ordering::Acquire);
                if recorded != 0 && recorded != pid {
                    // A child may inherit a lock held by a vanished parent
                    // thread. Atomically claim ownership from that stale PID.
                    if self
                        .owner_pid
                        .compare_exchange(recorded, pid, Ordering::AcqRel, Ordering::Relaxed)
                        .is_ok()
                    {
                        return ShardGuard { shard: self };
                    }
                }
                spins = 0;
            }
            core::hint::spin_loop();
        }
    }
}

struct ShardGuard<'a> {
    shard: &'a GuardedShard,
}

impl Drop for ShardGuard<'_> {
    #[inline(always)]
    fn drop(&mut self) {
        self.shard.owner_pid.store(0, Ordering::Release);
    }
}

static GUARDED_SHARDS: [GuardedShard; ARENA_SHARDS] = [const { GuardedShard::new() }; ARENA_SHARDS];
static CACHED_PID: AtomicI32 = AtomicI32::new(0);
static ATFORK_REGISTERED: AtomicBool = AtomicBool::new(false);
static INIT_LOCK: AtomicBool = AtomicBool::new(false);
static INIT_PROCESS_ID: AtomicI32 = AtomicI32::new(0);
static PAGE_SIZE: AtomicUsize = AtomicUsize::new(0);
static RESERVED_BYTES: AtomicUsize = AtomicUsize::new(0);
static RANDOM_FALLBACK: AtomicU64 = AtomicU64::new(0x9e37_79b9_7f4a_7c15);
static RANDOM_SEEDED: AtomicBool = AtomicBool::new(false);
static INSTANCE_MEMORY_LIMIT: AtomicUsize = AtomicUsize::new(0);

struct InitGuard;

impl Drop for InitGuard {
    fn drop(&mut self) {
        INIT_LOCK.store(false, Ordering::Release);
    }
}

fn current_pid() -> i32 {
    // SAFETY: getpid has no pointer arguments and cannot violate memory safety.
    unsafe { libc::getpid() }
}

extern "C" fn on_fork_child() {
    // POSIX guarantees getpid() is async-signal-safe and the child is
    // single-threaded while pthread_atfork child handlers execute.
    CACHED_PID.store(current_pid(), Ordering::Release);
}

#[cold]
fn init_cached_pid() -> i32 {
    let pid = current_pid();
    CACHED_PID.store(pid, Ordering::Release);
    if ATFORK_REGISTERED
        .compare_exchange(false, true, Ordering::AcqRel, Ordering::Relaxed)
        .is_ok()
    {
        // SAFETY: on_fork_child performs only an async-signal-safe getpid()
        // and atomic store. Called before acquiring any GuardedShard lock so
        // internal libc allocation for the handler node cannot deadlock.
        unsafe {
            libc::pthread_atfork(None, None, Some(on_fork_child));
        }
    }
    pid
}

#[inline(always)]
fn fast_pid() -> i32 {
    let pid = CACHED_PID.load(Ordering::Acquire);
    if pid != 0 {
        return pid;
    }
    init_cached_pid()
}

fn lock_init() -> InitGuard {
    let pid = current_pid();
    let recorded = INIT_PROCESS_ID.load(Ordering::Acquire);
    if recorded != pid {
        INIT_PROCESS_ID.store(pid, Ordering::Release);
        INIT_LOCK.store(false, Ordering::Release);
    }
    while INIT_LOCK
        .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
        .is_err()
    {
        core::hint::spin_loop();
    }
    InitGuard
}

#[inline(always)]
fn current_thread_id() -> usize {
    #[cfg(all(target_os = "linux", target_arch = "x86_64"))]
    {
        let tp: usize;
        // SAFETY: the x86-64 System V ELF TLS ABI guarantees %fs:0 holds the
        // calling thread's unique, constant, non-zero thread pointer without
        // invoking dynamic TLS initialization or allocation.
        unsafe {
            core::arch::asm!(
                "mov {}, fs:0",
                out(reg) tp,
                options(pure, readonly, nostack, preserves_flags)
            );
        }
        tp
    }
    #[cfg(not(all(target_os = "linux", target_arch = "x86_64")))]
    {
        // SAFETY: pthread_self has no pointer arguments or allocation side effects.
        unsafe { libc::pthread_self() as usize }
    }
}

#[inline(always)]
fn page_size() -> usize {
    let cached = PAGE_SIZE.load(Ordering::Relaxed);
    if cached != 0 {
        return cached;
    }
    page_size_slow()
}

#[cold]
fn page_size_slow() -> usize {
    let cached = PAGE_SIZE.load(Ordering::Acquire);
    if cached != 0 {
        return cached;
    }
    // SAFETY: sysconf has no pointer arguments. An invalid result is replaced
    // with the Linux minimum page size used by supported Ginux hosts.
    let probed = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
    let value = if probed >= 4096 {
        probed as usize
    } else {
        4096
    };
    PAGE_SIZE.store(value, Ordering::Release);
    value
}

#[inline(always)]
fn align_up(value: usize, alignment: usize) -> Option<usize> {
    value
        .checked_add(alignment.checked_sub(1)?)
        .map(|sum| sum & !(alignment - 1))
}

#[inline(always)]
fn valid_alignment(alignment: usize) -> bool {
    alignment >= core::mem::size_of::<usize>()
        && alignment <= MAX_ALIGNMENT
        && alignment.is_power_of_two()
}

/// Pure checked model used by the allocator and bounded defensive fuzzing.
#[doc(hidden)]
pub fn guarded_mapping_geometry(
    size: usize,
    alignment: usize,
    page: usize,
) -> Option<(usize, usize, usize)> {
    if !valid_alignment(alignment) || page < 4096 || !page.is_power_of_two() {
        return None;
    }
    let requested = cmp::max(size, 1);
    let slack = alignment.checked_sub(1)?.checked_add(page)?;
    let data_len = align_up(requested.checked_add(slack)?, page)?;
    let mapping_len = data_len.checked_add(page.checked_mul(2)?)?;
    Some((requested, data_len, mapping_len))
}

fn random_word() -> u64 {
    if !RANDOM_SEEDED.swap(true, Ordering::AcqRel) {
        #[cfg(target_os = "linux")]
        {
            let mut value = 0u64;
            // SAFETY: the destination is a valid local u64 for the supplied size.
            let result = unsafe {
                libc::syscall(
                    libc::SYS_getrandom,
                    &mut value as *mut u64,
                    core::mem::size_of::<u64>(),
                    0,
                )
            };
            if result == core::mem::size_of::<u64>() as libc::c_long {
                RANDOM_FALLBACK.store(value.max(1), Ordering::Release);
            }
        }
    }
    let mut old = RANDOM_FALLBACK.load(Ordering::Relaxed);
    loop {
        let mut next = old;
        next ^= next << 13;
        next ^= next >> 7;
        next ^= next << 17;
        match RANDOM_FALLBACK.compare_exchange_weak(old, next, Ordering::Relaxed, Ordering::Relaxed)
        {
            Ok(_) => return next,
            Err(observed) => old = observed,
        }
    }
}

#[cfg(target_os = "linux")]
fn set_errno(value: c_int) {
    // SAFETY: __errno_location returns the calling thread's valid errno slot.
    unsafe { *libc::__errno_location() = value };
}

#[cfg(not(target_os = "linux"))]
fn set_errno(_value: c_int) {}

fn abort_invalid_free() -> ! {
    #[cfg(target_os = "linux")]
    {
        // SAFETY: exit_group terminates the current process and has no pointer
        // arguments. It deliberately avoids allocator-dependent libc cleanup.
        unsafe { libc::syscall(libc::SYS_exit_group, 134) };
    }
    // SAFETY: the Linux syscall above does not return on supported production
    // targets. Other targets use abort solely for developer tests.
    unsafe { libc::abort() }
}

#[cfg(target_os = "linux")]
fn parse_decimal(bytes: &[u8]) -> Option<usize> {
    if bytes.is_empty() {
        return None;
    }
    let mut value = 0usize;
    for byte in bytes {
        if !byte.is_ascii_digit() {
            return None;
        }
        value = value.checked_mul(10)?.checked_add((byte - b'0') as usize)?;
    }
    Some(value)
}

#[cfg(target_os = "linux")]
fn read_small_file(path: &[u8]) -> Option<usize> {
    let mut buffer = [0u8; 64];
    // SAFETY: path is a static NUL-terminated byte string.
    let fd = unsafe {
        libc::open(
            path.as_ptr().cast::<c_char>(),
            libc::O_RDONLY | libc::O_CLOEXEC,
        )
    };
    if fd < 0 {
        return None;
    }
    // SAFETY: buffer is valid and writable for its complete length.
    let length = unsafe { libc::read(fd, buffer.as_mut_ptr().cast::<c_void>(), buffer.len()) };
    // SAFETY: fd was returned by open and is no longer used after this call.
    unsafe { libc::close(fd) };
    if length <= 0 {
        return None;
    }
    let end = buffer[..length as usize]
        .iter()
        .position(|byte| byte.is_ascii_whitespace())
        .unwrap_or(length as usize);
    parse_decimal(&buffer[..end])
}

#[cfg(not(target_os = "linux"))]
fn read_small_file(_path: &[u8]) -> Option<usize> {
    None
}

#[inline(always)]
fn instance_memory_limit() -> usize {
    let cached = INSTANCE_MEMORY_LIMIT.load(Ordering::Relaxed);
    if cached != 0 {
        return cached;
    }
    instance_memory_limit_slow()
}

#[cold]
fn instance_memory_limit_slow() -> usize {
    let cached = INSTANCE_MEMORY_LIMIT.load(Ordering::Acquire);
    if cached != 0 {
        return cached;
    }
    let limit = read_small_file(b"/sys/fs/cgroup/memory.max\0").unwrap_or(usize::MAX);
    INSTANCE_MEMORY_LIMIT.store(limit.max(1), Ordering::Release);
    limit
}

fn evict_guarded_caches() {
    let guard_overhead = page_size() * 2;
    for shard in &GUARDED_SHARDS {
        let mut to_unmap = [CachedMapping::EMPTY; GUARDED_CACHE_CAP];
        let count;
        {
            let _guard = shard.lock();
            // SAFETY: serialized by shard lock.
            let inner = unsafe { &mut *shard.inner.get() };
            count = inner.cache_len;
            to_unmap[..count].copy_from_slice(&inner.cache[..count]);
            inner.cache_len = 0;
            inner.cached_bytes = 0;
        }
        for entry in &to_unmap[..count] {
            // SAFETY: each cached mapping was exclusively owned by this shard cache.
            unsafe {
                libc::munmap(
                    entry.mapping as *mut c_void,
                    entry.data_len + guard_overhead,
                )
            };
            RESERVED_BYTES.fetch_sub(entry.data_len, Ordering::AcqRel);
        }
    }
}

fn reserve_capacity_once(size: usize) -> bool {
    let limit = instance_memory_limit();
    let mut current = RESERVED_BYTES.load(Ordering::Acquire);
    loop {
        let Some(next) = bounded_add(current, size, limit) else {
            return false;
        };
        match RESERVED_BYTES.compare_exchange_weak(
            current,
            next,
            Ordering::AcqRel,
            Ordering::Acquire,
        ) {
            Ok(_) => return true,
            Err(observed) => current = observed,
        }
    }
}

fn reserve_capacity(size: usize) -> bool {
    if reserve_capacity_once(size) {
        return true;
    }
    evict_guarded_caches();
    reserve_capacity_once(size)
}

fn bounded_add(current: usize, additional: usize, limit: usize) -> Option<usize> {
    let next = current.checked_add(additional)?;
    (next <= limit).then_some(next)
}

fn arena_live_bytes(shard: usize, class_idx: usize) -> usize {
    let id = arena_id(shard, class_idx);
    let hot = &ARENA_HOT[id];
    let shift = 4 + class_idx;
    let class = 1usize << shift;
    let claimed = hot.claimed_bytes.load(Ordering::Acquire);
    let cached = hot
        .cache_count
        .load(Ordering::Acquire)
        .saturating_mul(class);
    let mut remote_bytes = 0usize;
    let remote = &ARENA_REMOTE_META[id];
    if remote.has_ever.load(Ordering::Acquire) {
        let words = (ARENA_BYTES >> shift).div_ceil(64);
        let mask_words = words.div_ceil(64);
        for (m, mask_atom) in remote.word_mask.iter().enumerate().take(mask_words) {
            let mut mask = mask_atom.load(Ordering::Acquire);
            while mask != 0 {
                let b = mask.trailing_zeros() as usize;
                mask &= mask - 1;
                let word = (m << 6) + b;
                let count = ARENA_REMOTE_FREED[id][word]
                    .load(Ordering::Acquire)
                    .count_ones();
                remote_bytes = remote_bytes.saturating_add((count as usize) * class);
            }
        }
    }
    claimed.saturating_sub(cached).saturating_sub(remote_bytes)
}

fn total_live_bytes() -> usize {
    let mut total = 0usize;
    for shard in &GUARDED_SHARDS {
        total = total.saturating_add(shard.live_bytes.load(Ordering::Acquire));
    }
    for shard in 0..ARENA_SHARDS {
        for class_idx in 0..SIZE_CLASSES.len() {
            total = total.saturating_add(arena_live_bytes(shard, class_idx));
        }
    }
    total
}

#[cfg(test)]
fn total_live_allocations() -> usize {
    let mut total = 0usize;
    for shard in &GUARDED_SHARDS {
        total = total.saturating_add(shard.active_count.load(Ordering::Acquire));
    }
    total
}

#[inline(always)]
fn memory_pressure_high() -> bool {
    let limit = instance_memory_limit();
    limit != usize::MAX && total_live_bytes() >= limit.saturating_mul(4) / 5
}

#[inline(always)]
fn class_index(size: usize) -> Option<usize> {
    if size == 0 || size > 65_536 {
        return None;
    }
    if size <= 16 {
        return Some(0);
    }
    Some((usize::BITS - (size - 1).leading_zeros()) as usize - 4)
}

#[inline(always)]
fn thread_shard_for(identity: usize) -> usize {
    let fast_idx = ((identity >> 16) ^ (identity >> 23)) & (THREAD_SHARD_FAST_TABLE - 1);
    let packed = THREAD_SHARD_FAST[fast_idx].load(Ordering::Relaxed);
    let diff = packed ^ identity;
    if diff.wrapping_sub(1) < ARENA_SHARDS {
        return diff - 1;
    }
    thread_shard_slow(identity, fast_idx)
}

fn cache_fast_thread_shard(identity: usize, fast_idx: usize, shard: usize) {
    if identity & THREAD_SHARD_VALUE_MASK == 0 && identity != 0 {
        let _ = THREAD_SHARD_FAST[fast_idx].compare_exchange(
            0,
            identity | (shard + 1),
            Ordering::Release,
            Ordering::Relaxed,
        );
    }
}

#[cold]
fn thread_shard_slow(identity: usize, fast_idx: usize) -> usize {
    let key = identity.wrapping_add(1).max(1);
    let mut position = fast_idx & (THREAD_SHARD_TABLE - 1);
    for _ in 0..THREAD_SHARD_TABLE {
        let entry = &THREAD_SHARDS[position];
        let stored = entry.key.load(Ordering::Acquire);
        if stored == key {
            let value = entry.value.load(Ordering::Acquire);
            if value != 0 {
                let shard = (value - 1) & (ARENA_SHARDS - 1);
                cache_fast_thread_shard(identity, fast_idx, shard);
                return shard;
            }
        } else if stored == 0 {
            if entry
                .key
                .compare_exchange(0, key, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
            {
                let assigned = NEXT_THREAD_SHARD.fetch_add(1, Ordering::Relaxed);
                let shard = if assigned < OWNER_SHARDS {
                    assigned
                } else {
                    OWNER_SHARDS + (assigned % (ARENA_SHARDS - OWNER_SHARDS))
                };
                entry.value.store(shard + 1, Ordering::Release);
                cache_fast_thread_shard(identity, fast_idx, shard);
                return shard;
            }
            if entry.key.load(Ordering::Acquire) == key {
                let value = entry.value.load(Ordering::Acquire);
                if value != 0 {
                    let shard = (value - 1) & (ARENA_SHARDS - 1);
                    cache_fast_thread_shard(identity, fast_idx, shard);
                    return shard;
                }
            }
        }
        position = (position + 1) & (THREAD_SHARD_TABLE - 1);
    }
    OWNER_SHARDS
        + ((identity.wrapping_mul(0x9e37_79b9_7f4a_7c15) >> (usize::BITS as usize - 4))
            % (ARENA_SHARDS - OWNER_SHARDS))
}

#[inline(always)]
fn shard_probe(preferred: usize, probe: usize) -> usize {
    (preferred + probe) & (ARENA_SHARDS - 1)
}

#[inline(always)]
fn dir_hash(key: usize) -> usize {
    (key ^ (key >> 11)) & (DIRECTORY_ENTRIES - 1)
}

fn initialize_arena(id: usize, shard: usize, tp: usize) -> Option<usize> {
    let hot = &ARENA_HOT[id];
    let existing = hot.payload.load(Ordering::Acquire);
    if existing != 0 {
        return Some(existing);
    }
    let _guard = lock_init();
    let existing = hot.payload.load(Ordering::Acquire);
    if existing != 0 {
        return Some(existing);
    }
    // A slab arena has exactly one fixed-size payload mapping aligned to
    // ARENA_BYTES (1 MiB) and flanked by front and rear PROT_NONE guard pages.
    if !reserve_capacity(ARENA_BYTES) {
        return None;
    }
    let page = page_size();
    let Some(over_len) = ARENA_BYTES
        .checked_mul(2)
        .and_then(|span| page.checked_mul(2).and_then(|g| span.checked_add(g)))
    else {
        RESERVED_BYTES.fetch_sub(ARENA_BYTES, Ordering::AcqRel);
        return None;
    };
    // SAFETY: mmap is called with no input pointer and a checked length.
    let raw = unsafe {
        libc::mmap(
            ptr::null_mut(),
            over_len,
            libc::PROT_NONE,
            libc::MAP_PRIVATE | libc::MAP_ANONYMOUS,
            -1,
            0,
        )
    };
    if raw == libc::MAP_FAILED {
        RESERVED_BYTES.fetch_sub(ARENA_BYTES, Ordering::AcqRel);
        return None;
    }
    let raw_start = raw as usize;
    let raw_end = raw_start + over_len;
    let Some(payload) = align_up(raw_start + page, ARENA_BYTES) else {
        // SAFETY: raw and over_len came from the successful mmap above.
        unsafe { libc::munmap(raw, over_len) };
        RESERVED_BYTES.fetch_sub(ARENA_BYTES, Ordering::AcqRel);
        return None;
    };
    let keep_start = payload - page;
    let keep_end = payload + ARENA_BYTES + page;
    if keep_end > raw_end {
        // SAFETY: raw and over_len came from the successful mmap above.
        unsafe { libc::munmap(raw, over_len) };
        RESERVED_BYTES.fetch_sub(ARENA_BYTES, Ordering::AcqRel);
        return None;
    }
    if keep_start > raw_start {
        // SAFETY: [raw_start, keep_start) is an unused page-aligned prefix.
        unsafe { libc::munmap(raw_start as *mut c_void, keep_start - raw_start) };
    }
    if raw_end > keep_end {
        // SAFETY: [keep_end, raw_end) is an unused page-aligned suffix.
        unsafe { libc::munmap(keep_end as *mut c_void, raw_end - keep_end) };
    }
    // SAFETY: payload is the complete 1 MiB interior between the guard pages.
    if unsafe {
        libc::mprotect(
            payload as *mut c_void,
            ARENA_BYTES,
            libc::PROT_READ | libc::PROT_WRITE,
        )
    } != 0
    {
        // SAFETY: [keep_start, keep_end) is the trimmed mapping owned above.
        unsafe { libc::munmap(keep_start as *mut c_void, keep_end - keep_start) };
        RESERVED_BYTES.fetch_sub(ARENA_BYTES, Ordering::AcqRel);
        return None;
    }
    let key = payload >> DIRECTORY_SHIFT;
    let packed = ((key + 1) << DIRECTORY_VALUE_BITS) | (id + 1);
    let mut position = dir_hash(key);
    loop {
        if DIRECTORY[position].load(Ordering::Relaxed) == 0 {
            DIRECTORY[position].store(packed, Ordering::Release);
            break;
        }
        position = (position + 1) & (DIRECTORY_ENTRIES - 1);
    }
    let initial_owner = if shard < OWNER_SHARDS {
        tp
    } else {
        OWNER_SHARED
    };
    ARENA_REMOTE_META[id]
        .reserved_bytes
        .store(ARENA_BYTES, Ordering::Release);
    hot.cursor.store(random_word() as usize, Ordering::Release);
    hot.payload.store(payload, Ordering::Release);
    // Publish owner last (Release) so fast-path `ARENA_OWNER[id].load(Acquire) == tp`
    // guarantees `hot.payload` is already visible and non-zero.
    ARENA_OWNER[id].store(initial_owner, Ordering::Release);
    Some(payload)
}

fn drain_remote_into_cache(id: usize, class: usize, words: usize, cache: &mut LocalCache) -> usize {
    let hot = &ARENA_HOT[id];
    let remote = &ARENA_REMOTE_META[id];
    let live_map = &ARENA_LIVE[id];
    let remote_map = &ARENA_REMOTE_FREED[id];
    let mask_words = words.div_ceil(64);
    let mut cached_count = hot.cache_count.load(Ordering::Relaxed);
    for (m, mask_atom) in remote.word_mask.iter().enumerate().take(mask_words) {
        if mask_atom.load(Ordering::Relaxed) == 0 {
            continue;
        }
        let mut word_bits = mask_atom.swap(0, Ordering::AcqRel);
        while word_bits != 0 {
            let b = word_bits.trailing_zeros() as usize;
            word_bits &= word_bits - 1;
            let word = (m << 6) + b;
            if word >= words {
                break;
            }
            let freed = remote_map[word].swap(0, Ordering::AcqRel);
            if freed == 0 {
                continue;
            }
            let live_idx = live_word_index(id, word);
            let live = live_map[live_idx].load(Ordering::Relaxed);
            if (live & freed) != freed {
                abort_invalid_free();
            }
            live_map[live_idx].store(live & !freed, Ordering::Release);
            let freed_count = freed.count_ones() as usize;
            let mut pushed = 0usize;
            let mut rem = freed;
            while rem != 0 && cached_count < LOCAL_CACHE_CAP {
                let bit = rem.trailing_zeros() as usize;
                rem &= rem - 1;
                cache.slots[cached_count] = ((word << 6) + bit) as u16;
                cached_count += 1;
                pushed += 1;
            }
            let released_to_bitmap = freed_count - pushed;
            if released_to_bitmap > 0 {
                let cur_claimed = hot.claimed_bytes.load(Ordering::Relaxed);
                hot.claimed_bytes.store(
                    cur_claimed.saturating_sub(released_to_bitmap * class),
                    Ordering::Relaxed,
                );
            }
            hot.cursor.store(word, Ordering::Relaxed);
        }
    }
    hot.cache_count.store(cached_count, Ordering::Relaxed);
    cached_count
}

#[inline(always)]
fn pop_from_local_cache(
    id: usize,
    payload: usize,
    shift: usize,
    requested: usize,
    zero: bool,
    cache: &mut LocalCache,
    count: usize,
) -> *mut c_void {
    let next_count = count - 1;
    ARENA_HOT[id]
        .cache_count
        .store(next_count, Ordering::Relaxed);
    let slot = cache.slots[next_count] as usize;
    let word = slot >> 6;
    let mask = 1u64 << (slot & 63);
    let live_word = &ARENA_LIVE[id][live_word_index(id, word)];
    let prev = live_word.load(Ordering::Relaxed);
    live_word.store(prev | mask, Ordering::Release);
    let user = payload + (slot << shift);
    if zero {
        // SAFETY: this thread exclusively owns the newly allocated slot.
        unsafe { ptr::write_bytes(user as *mut u8, 0, requested) };
    }
    user as *mut c_void
}

#[inline(always)]
fn allocate_from_owned_arena(
    id: usize,
    payload: usize,
    shift: usize,
    requested: usize,
    zero: bool,
) -> Option<*mut c_void> {
    let hot = &ARENA_HOT[id];
    let count = hot.cache_count.load(Ordering::Relaxed);
    // SAFETY: caller verified `ARENA_OWNER[id] == current_thread_id()`.
    let cache = unsafe { &mut *hot.local_cache.get() };
    if count > 0 {
        return Some(pop_from_local_cache(
            id, payload, shift, requested, zero, cache, count,
        ));
    }
    allocate_from_owned_arena_refill(id, hot, payload, shift, requested, zero, cache)
}

fn allocate_from_owned_arena_refill(
    id: usize,
    hot: &ArenaHot,
    payload: usize,
    shift: usize,
    requested: usize,
    zero: bool,
    cache: &mut LocalCache,
) -> Option<*mut c_void> {
    let class = 1usize << shift;
    let slots = ARENA_BYTES >> shift;
    let words = slots.div_ceil(64);
    let word_mask = words - 1;
    let start_word = hot.cursor.load(Ordering::Relaxed) & word_mask;
    let live_map = &ARENA_LIVE[id];

    // Probe a bounded window of local bitmap words first so cross-thread frees
    // accumulate into full 64-slot words before the owner touches remote lines.
    let first_window = cmp::min(words, OWNER_SCAN_BEFORE_DRAIN);
    for step in 0..first_window {
        let word = (start_word + step) & word_mask;
        let live_idx = live_word_index(id, word);
        let bits = live_map[live_idx].load(Ordering::Relaxed);
        if bits != u64::MAX {
            let bit = (!bits).trailing_zeros() as usize;
            let slot = (word << 6) + bit;
            if slot >= slots {
                continue;
            }
            let mask = 1u64 << bit;
            live_map[live_idx].store(bits | mask, Ordering::Release);
            if step != 0 {
                hot.cursor.store(word, Ordering::Relaxed);
            }
            let cur_claimed = hot.claimed_bytes.load(Ordering::Relaxed);
            hot.claimed_bytes
                .store(cur_claimed + class, Ordering::Relaxed);
            let user = payload + (slot << shift);
            if zero {
                // SAFETY: this thread exclusively owns the newly allocated slot.
                unsafe { ptr::write_bytes(user as *mut u8, 0, requested) };
            }
            return Some(user as *mut c_void);
        }
    }

    if ANY_REMOTE_FREE.load(Ordering::Relaxed)
        && ARENA_REMOTE_META[id].has_ever.load(Ordering::Acquire)
    {
        let count = drain_remote_into_cache(id, class, words, cache);
        if count > 0 {
            return Some(pop_from_local_cache(
                id, payload, shift, requested, zero, cache, count,
            ));
        }
    }

    for step in first_window..words {
        let word = (start_word + step) & word_mask;
        let live_idx = live_word_index(id, word);
        let bits = live_map[live_idx].load(Ordering::Relaxed);
        if bits != u64::MAX {
            let bit = (!bits).trailing_zeros() as usize;
            let slot = (word << 6) + bit;
            if slot >= slots {
                continue;
            }
            let mask = 1u64 << bit;
            live_map[live_idx].store(bits | mask, Ordering::Release);
            hot.cursor.store(word, Ordering::Relaxed);
            let cur_claimed = hot.claimed_bytes.load(Ordering::Relaxed);
            hot.claimed_bytes
                .store(cur_claimed + class, Ordering::Relaxed);
            let user = payload + (slot << shift);
            if zero {
                // SAFETY: this thread exclusively owns the newly allocated slot.
                unsafe { ptr::write_bytes(user as *mut u8, 0, requested) };
            }
            return Some(user as *mut c_void);
        }
    }
    None
}

fn allocate_from_shared_arena(
    id: usize,
    payload: usize,
    shift: usize,
    requested: usize,
    zero: bool,
) -> Option<*mut c_void> {
    let hot = &ARENA_HOT[id];
    let live_map = &ARENA_LIVE[id];
    let class = 1usize << shift;
    let slots = ARENA_BYTES >> shift;
    let words = slots.div_ceil(64);
    let word_mask = words - 1;
    let start_word = hot.cursor.load(Ordering::Relaxed) & word_mask;
    for step in 0..words {
        let word = (start_word + step) & word_mask;
        let live_idx = live_word_index(id, word);
        let mut bits = live_map[live_idx].load(Ordering::Relaxed);
        while bits != u64::MAX {
            let bit = (!bits).trailing_zeros() as usize;
            let slot = (word << 6) + bit;
            if slot >= slots {
                break;
            }
            let mask = 1u64 << bit;
            let previous = live_map[live_idx].fetch_or(mask, Ordering::AcqRel);
            if previous & mask == 0 {
                if step != 0 {
                    hot.cursor.store(word, Ordering::Relaxed);
                }
                let user = payload + (slot << shift);
                hot.claimed_bytes.fetch_add(class, Ordering::Relaxed);
                if zero {
                    // SAFETY: this thread owns the selected live slot.
                    unsafe { ptr::write_bytes(user as *mut u8, 0, requested) };
                }
                return Some(user as *mut c_void);
            }
            bits = previous | mask;
        }
    }
    None
}

#[inline(always)]
fn allocate_slab(requested: usize, zero: bool) -> *mut c_void {
    let Some(class_index) = class_index(requested) else {
        return ptr::null_mut();
    };
    let shift = 4 + class_index;
    let tp = current_thread_id();
    let preferred = thread_shard_for(tp);

    let fast_id = arena_id(preferred, class_index);
    if ARENA_OWNER[fast_id].load(Ordering::Acquire) == tp {
        let fast_payload = ARENA_HOT[fast_id].payload.load(Ordering::Relaxed);
        if let Some(ptr) = allocate_from_owned_arena(fast_id, fast_payload, shift, requested, zero)
        {
            return ptr;
        }
    }

    allocate_slab_slow(class_index, shift, requested, zero, tp, preferred)
}

#[cold]
fn allocate_slab_slow(
    class_index: usize,
    shift: usize,
    requested: usize,
    zero: bool,
    tp: usize,
    preferred: usize,
) -> *mut c_void {
    for probe in 0..ARENA_SHARDS {
        let shard = shard_probe(preferred, probe);
        let id = arena_id(shard, class_index);
        let Some(payload) = initialize_arena(id, shard, tp) else {
            continue;
        };
        let owner = ARENA_OWNER[id].load(Ordering::Acquire);
        if owner == tp {
            if let Some(ptr) = allocate_from_owned_arena(id, payload, shift, requested, zero) {
                return ptr;
            }
        } else if owner == OWNER_SHARED {
            if let Some(ptr) = allocate_from_shared_arena(id, payload, shift, requested, zero) {
                return ptr;
            }
        }
    }
    set_errno(libc::ENOMEM);
    ptr::null_mut()
}

fn allocate_guarded(size: usize, alignment: usize, zero: bool) -> *mut c_void {
    if !valid_alignment(alignment) {
        set_errno(libc::EINVAL);
        return ptr::null_mut();
    }
    let page = page_size();
    let (requested, data_len, mapping_len) = match guarded_mapping_geometry(size, alignment, page) {
        Some(geometry) => geometry,
        None => {
            set_errno(libc::ENOMEM);
            return ptr::null_mut();
        }
    };

    let tp = current_thread_id();
    let preferred = thread_shard_for(tp);
    let shard = &GUARDED_SHARDS[preferred];

    // Fast path: reuse an already-guarded mapping from this thread's shard cache,
    // preserving its initial randomized sub-page offset when alignment permits.
    {
        let _guard = shard.lock();
        // SAFETY: serialized by shard lock.
        let inner = unsafe { &mut *shard.inner.get() };
        let active = shard.active_count.load(Ordering::Relaxed);
        if active < (GUARDED_SHARD_SLOTS * 3) / 4 {
            if let Some(cached) = inner.pop_cached(data_len) {
                let data = cached.mapping + page;
                let user = if cached.user & (alignment - 1) == 0
                    && cached
                        .user
                        .checked_add(requested)
                        .is_some_and(|end| end <= data + data_len)
                {
                    Some(cached.user)
                } else {
                    align_up(data, alignment).filter(|addr| {
                        addr.checked_add(requested)
                            .is_some_and(|end| end <= data + data_len)
                    })
                };
                if let Some(user) = user {
                    if zero {
                        // SAFETY: user..user+requested lies inside the writable guarded mapping.
                        unsafe { ptr::write_bytes(user as *mut u8, 0, requested) };
                    }
                    let generation = inner.generation;
                    inner.generation = generation.wrapping_add(1).max(1);
                    let meta = SlotMeta {
                        mapping: cached.mapping,
                        data_len: cached.data_len,
                        requested,
                        gen_and_align: SlotMeta::pack(generation, alignment),
                    };
                    if inner.insert_slot(user, meta, active) {
                        shard.active_count.store(active + 1, Ordering::Release);
                        let cur = shard.live_bytes.load(Ordering::Relaxed);
                        shard.live_bytes.store(cur + requested, Ordering::Release);
                        return user as *mut c_void;
                    }
                }
                if !inner.push_cached(cached) {
                    drop(_guard);
                    // SAFETY: exclusively popped from cache above.
                    unsafe {
                        libc::munmap(cached.mapping as *mut c_void, cached.data_len + page * 2)
                    };
                    RESERVED_BYTES.fetch_sub(cached.data_len, Ordering::AcqRel);
                }
            }
        }
    }

    // Slow path: allocate a fresh guarded mapping outside the shard lock.
    let charge = data_len;
    if !reserve_capacity(charge) {
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    }
    // SAFETY: mmap is called with no input pointer and a checked length.
    let mapping = unsafe {
        libc::mmap(
            ptr::null_mut(),
            mapping_len,
            libc::PROT_NONE,
            libc::MAP_PRIVATE | libc::MAP_ANONYMOUS,
            -1,
            0,
        )
    };
    if mapping == libc::MAP_FAILED {
        RESERVED_BYTES.fetch_sub(charge, Ordering::AcqRel);
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    }
    let data = mapping as usize + page;
    let offset = (random_word() as usize & (page - 1)) & !(DEFAULT_ALIGNMENT - 1);
    let Some(user) = align_up(data + offset, alignment) else {
        // SAFETY: mapping and length came from the successful mmap above.
        unsafe { libc::munmap(mapping, mapping_len) };
        RESERVED_BYTES.fetch_sub(charge, Ordering::AcqRel);
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    };
    if user
        .checked_add(requested)
        .is_none_or(|end| end > data + data_len)
    {
        // SAFETY: mapping and length came from the successful mmap above.
        unsafe { libc::munmap(mapping, mapping_len) };
        RESERVED_BYTES.fetch_sub(charge, Ordering::AcqRel);
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    }
    // SAFETY: data identifies the complete interior page range of the mapping.
    if unsafe {
        libc::mprotect(
            data as *mut c_void,
            data_len,
            libc::PROT_READ | libc::PROT_WRITE,
        )
    } != 0
    {
        // SAFETY: mapping and length came from the successful mmap above.
        unsafe { libc::munmap(mapping, mapping_len) };
        RESERVED_BYTES.fetch_sub(charge, Ordering::AcqRel);
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    }
    if zero {
        // SAFETY: user..user+requested is inside the writable interior mapping.
        unsafe { ptr::write_bytes(user as *mut u8, 0, requested) };
    }

    for probe in 0..ARENA_SHARDS {
        let target_shard = &GUARDED_SHARDS[shard_probe(preferred, probe)];
        let _guard = target_shard.lock();
        let active = target_shard.active_count.load(Ordering::Relaxed);
        if active >= (GUARDED_SHARD_SLOTS * 3) / 4 {
            continue;
        }
        // SAFETY: serialized by target_shard lock.
        let inner = unsafe { &mut *target_shard.inner.get() };
        let generation = inner.generation;
        inner.generation = generation.wrapping_add(1).max(1);
        let meta = SlotMeta {
            mapping: mapping as usize,
            data_len,
            requested,
            gen_and_align: SlotMeta::pack(generation, alignment),
        };
        if inner.insert_slot(user, meta, active) {
            target_shard
                .active_count
                .store(active + 1, Ordering::Release);
            let cur = target_shard.live_bytes.load(Ordering::Relaxed);
            target_shard
                .live_bytes
                .store(cur + requested, Ordering::Release);
            return user as *mut c_void;
        }
    }

    // SAFETY: mapping was never published into any shard table.
    unsafe { libc::munmap(mapping, mapping_len) };
    RESERVED_BYTES.fetch_sub(charge, Ordering::AcqRel);
    set_errno(libc::ENOMEM);
    ptr::null_mut()
}

#[inline(always)]
fn allocate(size: usize, alignment: usize, zero: bool) -> *mut c_void {
    if !valid_alignment(alignment) {
        set_errno(libc::EINVAL);
        return ptr::null_mut();
    }
    let requested = cmp::max(size, 1);
    if alignment <= DEFAULT_ALIGNMENT && requested <= *SIZE_CLASSES.last().unwrap() {
        return allocate_slab(requested, zero);
    }
    allocate_guarded(size, alignment, zero)
}

#[inline(always)]
fn slab_slot(pointer: *mut c_void) -> Option<(usize, usize, usize)> {
    let address = pointer as usize;
    let key = address >> DIRECTORY_SHIFT;
    let target_key = key + 1;
    let position = dir_hash(key);
    let entry = DIRECTORY[position].load(Ordering::Acquire);
    if entry == 0 {
        return None;
    }
    if (entry >> DIRECTORY_VALUE_BITS) == target_key {
        let id = (entry & DIRECTORY_VALUE_MASK) - 1;
        let shift = 4 + (id & 0xf);
        let class = 1usize << shift;
        let offset = address & (ARENA_BYTES - 1);
        if offset & (class - 1) != 0 {
            abort_invalid_free();
        }
        return Some((id, offset >> shift, class));
    }
    slab_slot_probe_slow(address, target_key, position)
}

#[cold]
fn slab_slot_probe_slow(
    address: usize,
    target_key: usize,
    start: usize,
) -> Option<(usize, usize, usize)> {
    let mut position = (start + 1) & (DIRECTORY_ENTRIES - 1);
    for _ in 1..DIRECTORY_ENTRIES {
        let entry = DIRECTORY[position].load(Ordering::Acquire);
        if entry == 0 {
            return None;
        }
        if (entry >> DIRECTORY_VALUE_BITS) == target_key {
            let id = (entry & DIRECTORY_VALUE_MASK) - 1;
            let shift = 4 + (id & 0xf);
            let class = 1usize << shift;
            let offset = address & (ARENA_BYTES - 1);
            if offset & (class - 1) != 0 {
                abort_invalid_free();
            }
            return Some((id, offset >> shift, class));
        }
        position = (position + 1) & (DIRECTORY_ENTRIES - 1);
    }
    None
}

fn guarded_lookup_size_and_align(pointer: usize) -> Option<(usize, usize)> {
    let preferred = thread_shard_for(current_thread_id());
    for probe in 0..ARENA_SHARDS {
        let shard = &GUARDED_SHARDS[shard_probe(preferred, probe)];
        if shard.active_count.load(Ordering::Acquire) == 0 {
            continue;
        }
        let _guard = shard.lock();
        // SAFETY: serialized by shard lock.
        let inner = unsafe { &*shard.inner.get() };
        if let Some(idx) = inner.find_slot_index(pointer) {
            let meta = inner.slot_meta[idx];
            return Some((meta.requested, meta.alignment()));
        }
    }
    None
}

fn allocation_size(pointer: *mut c_void) -> Option<usize> {
    if pointer.is_null() {
        return Some(0);
    }
    if let Some((id, slot, class)) = slab_slot(pointer) {
        let word = slot >> 6;
        let mask = 1u64 << (slot & 63);
        let live = ARENA_LIVE[id][live_word_index(id, word)].load(Ordering::Acquire) & mask != 0;
        let remotely_freed = ANY_REMOTE_FREE.load(Ordering::Relaxed)
            && ARENA_REMOTE_META[id].has_ever.load(Ordering::Acquire)
            && (ARENA_REMOTE_FREED[id][word].load(Ordering::Acquire) & mask != 0);
        return (live && !remotely_freed).then_some(class);
    }
    guarded_lookup_size_and_align(pointer as usize).map(|(requested, _)| requested)
}

#[inline(always)]
fn deallocate(pointer: *mut c_void) {
    if pointer.is_null() {
        return;
    }
    if let Some((id, slot, class)) = slab_slot(pointer) {
        let word = slot >> 6;
        let mask = 1u64 << (slot & 63);
        let tp = current_thread_id();
        let owner = ARENA_OWNER[id].load(Ordering::Relaxed);
        if owner == tp {
            let live_word = &ARENA_LIVE[id][live_word_index(id, word)];
            let bits = live_word.load(Ordering::Relaxed);
            if bits & mask == 0 {
                abort_invalid_free();
            }
            if ANY_REMOTE_FREE.load(Ordering::Relaxed)
                && ARENA_REMOTE_META[id].has_ever.load(Ordering::Acquire)
                && (ARENA_REMOTE_FREED[id][word].load(Ordering::Acquire) & mask != 0)
            {
                abort_invalid_free();
            }
            if class >= 4096 && class >= page_size() && memory_pressure_high() {
                // SAFETY: page-sized classes are page aligned and still live.
                unsafe { libc::madvise(pointer, class, libc::MADV_DONTNEED) };
            }
            live_word.store(bits & !mask, Ordering::Release);
            let hot = &ARENA_HOT[id];
            let count = hot.cache_count.load(Ordering::Relaxed);
            if count < LOCAL_CACHE_CAP {
                // SAFETY: owner == tp guarantees exclusive access to local_cache.
                let cache = unsafe { &mut *hot.local_cache.get() };
                cache.slots[count] = slot as u16;
                hot.cache_count.store(count + 1, Ordering::Relaxed);
            } else {
                let cur_claimed = hot.claimed_bytes.load(Ordering::Relaxed);
                hot.claimed_bytes
                    .store(cur_claimed - class, Ordering::Relaxed);
                hot.cursor.store(word, Ordering::Relaxed);
            }
            return;
        }
        deallocate_slab_non_owner(id, pointer, class, word, mask, owner);
        return;
    }

    deallocate_guarded(pointer as usize);
}

fn deallocate_slab_non_owner(
    id: usize,
    pointer: *mut c_void,
    class: usize,
    word: usize,
    mask: u64,
    owner: usize,
) {
    let live_word = &ARENA_LIVE[id][live_word_index(id, word)];
    if owner == OWNER_SHARED {
        if class >= 4096 && class >= page_size() && memory_pressure_high() {
            if live_word.load(Ordering::Acquire) & mask == 0 {
                abort_invalid_free();
            }
            // SAFETY: page-sized classes are page aligned and still live.
            unsafe { libc::madvise(pointer, class, libc::MADV_DONTNEED) };
        }
        if live_word.fetch_and(!mask, Ordering::AcqRel) & mask == 0 {
            abort_invalid_free();
        }
        let hot = &ARENA_HOT[id];
        hot.claimed_bytes.fetch_sub(class, Ordering::Relaxed);
        hot.cursor.store(word, Ordering::Relaxed);
        return;
    }
    // Remote free into another thread's owned arena: never touches `ARENA_HOT`.
    if live_word.load(Ordering::Acquire) & mask == 0 {
        abort_invalid_free();
    }
    if class >= 4096 && class >= page_size() && memory_pressure_high() {
        // SAFETY: page-sized classes are page aligned and still live.
        unsafe { libc::madvise(pointer, class, libc::MADV_DONTNEED) };
    }
    if !ANY_REMOTE_FREE.load(Ordering::Relaxed) {
        ANY_REMOTE_FREE.store(true, Ordering::Release);
    }
    let remote = &ARENA_REMOTE_META[id];
    if !remote.has_ever.load(Ordering::Relaxed) {
        remote.has_ever.store(true, Ordering::Release);
    }
    let prev = ARENA_REMOTE_FREED[id][word].fetch_or(mask, Ordering::AcqRel);
    if prev & mask != 0 {
        abort_invalid_free();
    }
    if prev == 0 {
        let m = word >> 6;
        let wbit = 1u64 << (word & 63);
        remote.word_mask[m].fetch_or(wbit, Ordering::Release);
    }
}

fn deallocate_guarded(address: usize) {
    let preferred = thread_shard_for(current_thread_id());
    let pressure = memory_pressure_high();
    let guard_overhead = page_size() * 2;
    for probe in 0..ARENA_SHARDS {
        let shard = &GUARDED_SHARDS[shard_probe(preferred, probe)];
        if shard.active_count.load(Ordering::Acquire) == 0 {
            continue;
        }
        let mut unmap_entry: Option<CachedMapping> = None;
        let mut found = false;
        {
            let _guard = shard.lock();
            // SAFETY: serialized by shard lock.
            let inner = unsafe { &mut *shard.inner.get() };
            if let Some(idx) = inner.find_slot_index(address) {
                found = true;
                let meta = inner.remove_slot_at(idx);
                if meta.generation() == 0 {
                    abort_invalid_free();
                }
                let active = shard.active_count.load(Ordering::Relaxed);
                shard
                    .active_count
                    .store(active.saturating_sub(1), Ordering::Release);
                let cur = shard.live_bytes.load(Ordering::Relaxed);
                shard
                    .live_bytes
                    .store(cur.saturating_sub(meta.requested), Ordering::Release);

                let entry = CachedMapping {
                    mapping: meta.mapping,
                    data_len: meta.data_len,
                    user: address,
                };
                if pressure || !inner.push_cached(entry) {
                    unmap_entry = Some(entry);
                }
            }
        }
        if found {
            if let Some(entry) = unmap_entry {
                // SAFETY: the mapping was removed from the shard table and not cached.
                if unsafe {
                    libc::munmap(
                        entry.mapping as *mut c_void,
                        entry.data_len + guard_overhead,
                    )
                } != 0
                {
                    abort_invalid_free();
                }
                RESERVED_BYTES.fetch_sub(entry.data_len, Ordering::AcqRel);
            }
            if pressure {
                evict_guarded_caches();
            }
            return;
        }
    }
    abort_invalid_free();
}

fn reallocate(pointer: *mut c_void, size: usize) -> *mut c_void {
    if pointer.is_null() {
        return allocate(size, DEFAULT_ALIGNMENT, false);
    }
    if size == 0 {
        deallocate(pointer);
        return ptr::null_mut();
    }
    let (old_size, alignment) = if let Some((id, slot, class)) = slab_slot(pointer) {
        let word = slot >> 6;
        let mask = 1u64 << (slot & 63);
        let live = ARENA_LIVE[id][live_word_index(id, word)].load(Ordering::Acquire) & mask != 0;
        let remotely_freed = ANY_REMOTE_FREE.load(Ordering::Relaxed)
            && ARENA_REMOTE_META[id].has_ever.load(Ordering::Acquire)
            && (ARENA_REMOTE_FREED[id][word].load(Ordering::Acquire) & mask != 0);
        if !live || remotely_freed {
            abort_invalid_free();
        }
        (class, DEFAULT_ALIGNMENT)
    } else if let Some(info) = guarded_lookup_size_and_align(pointer as usize) {
        info
    } else {
        abort_invalid_free();
    };
    if size <= old_size {
        return pointer;
    }
    let replacement = allocate(size, alignment, false);
    if replacement.is_null() {
        return ptr::null_mut();
    }
    // SAFETY: both allocations are live, non-overlapping, and valid for the
    // minimum of their requested sizes.
    unsafe {
        ptr::copy_nonoverlapping(
            pointer.cast::<u8>(),
            replacement.cast::<u8>(),
            cmp::min(old_size, size),
        )
    };
    deallocate(pointer);
    replacement
}

fn allocation_usable_size_for(size: usize, alignment: usize) -> Option<usize> {
    if !valid_alignment(alignment) {
        return None;
    }
    let requested = cmp::max(size, 1);
    if alignment <= DEFAULT_ALIGNMENT {
        if let Some(index) = class_index(requested) {
            return Some(SIZE_CLASSES[index]);
        }
    }
    guarded_mapping_geometry(size, alignment, page_size()).map(|_| requested)
}

fn reallocate_with_options(
    pointer: *mut c_void,
    size: usize,
    alignment: usize,
    zero: bool,
) -> *mut c_void {
    if pointer.is_null() {
        return allocate(size, alignment, zero);
    }
    if size == 0 {
        deallocate(pointer);
        return ptr::null_mut();
    }
    if !valid_alignment(alignment) {
        set_errno(libc::EINVAL);
        return ptr::null_mut();
    }
    let Some(old_size) = allocation_size(pointer) else {
        abort_invalid_free();
    };
    if size <= old_size && (pointer as usize).is_multiple_of(alignment) {
        return pointer;
    }
    let replacement = allocate(size, alignment, zero);
    if replacement.is_null() {
        return ptr::null_mut();
    }
    // SAFETY: both allocations are live and non-overlapping. The replacement
    // is zero-filled before the preserved prefix is copied when requested.
    unsafe {
        ptr::copy_nonoverlapping(
            pointer.cast::<u8>(),
            replacement.cast::<u8>(),
            cmp::min(old_size, size),
        )
    };
    deallocate(pointer);
    replacement
}

#[cfg(not(test))]
#[no_mangle]
/// The C `malloc` entry point.
///
/// # Safety
///
/// Callers follow the C allocation contract for the returned block.
pub unsafe extern "C" fn malloc(size: usize) -> *mut c_void {
    let requested = cmp::max(size, 1);
    if requested <= 65_536 {
        return allocate_slab(requested, false);
    }
    allocate_guarded(size, DEFAULT_ALIGNMENT, false)
}

#[cfg(not(test))]
#[no_mangle]
/// The C `free` entry point.
///
/// # Safety
///
/// `pointer` is null or a live block from this allocator, as C requires.
pub unsafe extern "C" fn free(pointer: *mut c_void) {
    deallocate(pointer)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn calloc(count: usize, size: usize) -> *mut c_void {
    let Some(total) = count.checked_mul(size) else {
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    };
    allocate(total, DEFAULT_ALIGNMENT, true)
}

#[cfg(not(test))]
#[no_mangle]
/// The C `realloc` entry point.
///
/// # Safety
///
/// `pointer` is null or a live block from this allocator, as C requires.
pub unsafe extern "C" fn realloc(pointer: *mut c_void, size: usize) -> *mut c_void {
    reallocate(pointer, size)
}

#[cfg(not(test))]
#[no_mangle]
/// Store an aligned allocation in the caller-provided output pointer.
///
/// # Safety
///
/// `output` must be writable for one pointer, as required by POSIX.
pub unsafe extern "C" fn posix_memalign(
    output: *mut *mut c_void,
    alignment: usize,
    size: usize,
) -> c_int {
    if output.is_null() || !valid_alignment(alignment) {
        return libc::EINVAL;
    }
    let allocation = allocate(size, alignment, false);
    if allocation.is_null() {
        return libc::ENOMEM;
    }
    // SAFETY: the caller provided a non-null output pointer as required by the
    // posix_memalign ABI.
    unsafe { output.write(allocation) };
    0
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn aligned_alloc(alignment: usize, size: usize) -> *mut c_void {
    if !size.is_multiple_of(alignment.max(1)) {
        set_errno(libc::EINVAL);
        return ptr::null_mut();
    }
    allocate(size, alignment, false)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn memalign(alignment: usize, size: usize) -> *mut c_void {
    allocate(size, alignment, false)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn valloc(size: usize) -> *mut c_void {
    allocate(size, page_size(), false)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn pvalloc(size: usize) -> *mut c_void {
    let Some(rounded) = align_up(cmp::max(size, 1), page_size()) else {
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    };
    allocate(rounded, page_size(), false)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn reallocarray(pointer: *mut c_void, count: usize, size: usize) -> *mut c_void {
    let Some(total) = count.checked_mul(size) else {
        set_errno(libc::ENOMEM);
        return ptr::null_mut();
    };
    reallocate(pointer, total)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn malloc_usable_size(pointer: *mut c_void) -> usize {
    allocation_size(pointer).unwrap_or_else(|| abort_invalid_free())
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn cfree(pointer: *mut c_void) {
    deallocate(pointer)
}

fn mallocx_alignment(flags: c_int) -> usize {
    let lg = (flags as usize) & 0x3f;
    if lg == 0 {
        DEFAULT_ALIGNMENT
    } else {
        1usize.checked_shl(lg as u32).unwrap_or(0)
    }
}

fn mallocx_options(flags: c_int) -> Option<(usize, bool)> {
    const SUPPORTED_FLAGS: c_int = 0x7f;
    if flags < 0 || flags & !SUPPORTED_FLAGS != 0 {
        return None;
    }
    let alignment = mallocx_alignment(flags);
    valid_alignment(alignment).then_some((alignment, flags & 0x40 != 0))
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn mallocx(size: usize, flags: c_int) -> *mut c_void {
    let Some((alignment, zero)) = mallocx_options(flags) else {
        set_errno(libc::EINVAL);
        return ptr::null_mut();
    };
    allocate(size, alignment, zero)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn rallocx(pointer: *mut c_void, size: usize, flags: c_int) -> *mut c_void {
    let Some((alignment, zero)) = mallocx_options(flags) else {
        set_errno(libc::EINVAL);
        return ptr::null_mut();
    };
    reallocate_with_options(pointer, size, alignment, zero)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn xallocx(
    pointer: *mut c_void,
    size: usize,
    _extra: usize,
    _flags: c_int,
) -> usize {
    match allocation_size(pointer) {
        Some(current) if size <= current => current,
        Some(current) => current,
        None => abort_invalid_free(),
    }
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn sallocx(pointer: *mut c_void, _flags: c_int) -> usize {
    malloc_usable_size(pointer)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn dallocx(pointer: *mut c_void, _flags: c_int) {
    deallocate(pointer)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn sdallocx(pointer: *mut c_void, _size: usize, _flags: c_int) {
    deallocate(pointer)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn nallocx(size: usize, flags: c_int) -> usize {
    mallocx_options(flags)
        .and_then(|(alignment, _)| allocation_usable_size_for(size, alignment))
        .unwrap_or(0)
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn mallctl(
    _name: *const c_char,
    _old: *mut c_void,
    _old_len: *mut usize,
    _new: *mut c_void,
    _new_len: usize,
) -> c_int {
    libc::ENOENT
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn mallctlnametomib(
    _name: *const c_char,
    _mib: *mut usize,
    _mib_len: *mut usize,
) -> c_int {
    libc::ENOENT
}

#[cfg(not(test))]
#[no_mangle]
pub extern "C" fn mallctlbymib(
    _mib: *const usize,
    _mib_len: usize,
    _old: *mut c_void,
    _old_len: *mut usize,
    _new: *mut c_void,
    _new_len: usize,
) -> c_int {
    libc::ENOENT
}

#[cfg(not(test))]
#[no_mangle]
/// Write the allocator summary through a jemalloc-compatible callback.
///
/// # Safety
///
/// The callback and opaque context must satisfy the jemalloc callback ABI.
pub unsafe extern "C" fn malloc_stats_print(
    callback: Option<unsafe extern "C" fn(*mut c_void, *const c_char)>,
    opaque: *mut c_void,
    _options: *const c_char,
) {
    static MESSAGE: &[u8] = b"ginux-allocator: guarded arena allocator\n\0";
    if let Some(write) = callback {
        // SAFETY: MESSAGE is static and NUL terminated as required by the API.
        unsafe { write(opaque, MESSAGE.as_ptr().cast::<c_char>()) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    static TEST_ALLOCATOR_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn allocation_is_aligned_guarded_and_tracked() {
        let _guard = TEST_ALLOCATOR_LOCK.lock().expect("allocator test lock");
        let pointer = allocate(123, 64, false);
        assert!(!pointer.is_null());
        assert_eq!(pointer as usize % 64, 0);
        assert_eq!(allocation_size(pointer), Some(123));
        assert!(total_live_allocations() >= 1);
        deallocate(pointer);
        assert_eq!(total_live_allocations(), 0);
    }

    #[test]
    fn calloc_and_reallocate_preserve_data() {
        let _guard = TEST_ALLOCATOR_LOCK.lock().expect("allocator test lock");
        let pointer = allocate(32, DEFAULT_ALIGNMENT, true);
        assert!(!pointer.is_null());
        // SAFETY: pointer refers to a live 32-byte allocation.
        let bytes = unsafe { core::slice::from_raw_parts_mut(pointer.cast::<u8>(), 32) };
        assert!(bytes.iter().all(|byte| *byte == 0));
        bytes.copy_from_slice(&[0x5a; 32]);
        let replacement = reallocate(pointer, 64);
        assert!(!replacement.is_null());
        // SAFETY: replacement refers to a live 64-byte allocation.
        let copied = unsafe { core::slice::from_raw_parts(replacement.cast::<u8>(), 32) };
        assert!(copied.iter().all(|byte| *byte == 0x5a));
        deallocate(replacement);
    }

    #[test]
    fn arithmetic_and_alignment_fail_closed() {
        assert!(allocate(8, 3, false).is_null());
        assert!(allocate(usize::MAX, DEFAULT_ALIGNMENT, false).is_null());
        assert_eq!(align_up(17, 16), Some(32));
        assert_eq!(nallocx_for_test(17, 4), 32);
        assert_eq!(mallocx_alignment(4), 16);
    }

    #[test]
    fn guarded_geometry_is_checked_and_contains_requested_bytes() {
        for alignment in [16, 64, 4096, MAX_ALIGNMENT] {
            for size in [0, 1, alignment, 65_537, usize::MAX] {
                if let Some((requested, data, mapping)) =
                    guarded_mapping_geometry(size, alignment, 4096)
                {
                    assert!(requested >= 1);
                    assert!(data >= requested);
                    assert!(mapping >= data + 8192);
                    assert_eq!(data % 4096, 0);
                } else {
                    assert_eq!(size, usize::MAX);
                }
            }
        }
        assert!(guarded_mapping_geometry(1, 3, 4096).is_none());
        assert!(guarded_mapping_geometry(1, 16, 0).is_none());
    }

    #[test]
    fn bounded_accounting_model_never_wraps_or_exceeds_limit() {
        for limit in 0usize..=64 {
            for current in 0usize..=80 {
                for additional in 0usize..=80 {
                    let result = bounded_add(current, additional, limit);
                    assert_eq!(
                        result,
                        current
                            .checked_add(additional)
                            .filter(|next| *next <= limit)
                    );
                }
            }
        }
        assert_eq!(bounded_add(usize::MAX, 1, usize::MAX), None);
    }

    #[test]
    fn size_class_model_is_monotonic_and_complete() {
        for pair in SIZE_CLASSES.windows(2) {
            assert!(pair[0] < pair[1]);
            assert_eq!(pair[1], pair[0] * 2);
        }
        for size in 1usize..=*SIZE_CLASSES.last().unwrap() {
            let index = class_index(size).expect("covered allocation size");
            assert!(SIZE_CLASSES[index] >= size);
            if index > 0 {
                assert!(SIZE_CLASSES[index - 1] < size);
            }
        }
    }

    #[test]
    fn shard_fallback_visits_every_arena_once() {
        for preferred in 0..ARENA_SHARDS {
            let mut seen = 0usize;
            for probe in 0..ARENA_SHARDS {
                let shard = shard_probe(preferred, probe);
                assert!(shard < ARENA_SHARDS);
                let bit = 1usize << shard;
                assert_eq!(seen & bit, 0);
                seen |= bit;
            }
            assert_eq!(seen, (1usize << ARENA_SHARDS) - 1);
        }
    }

    #[test]
    fn full_arena_fallback_never_invents_capacity_and_freed_slots_recover() {
        let _guard = TEST_ALLOCATOR_LOCK.lock().expect("allocator test lock");
        let class_index = SIZE_CLASSES.len() - 1;
        let class = SIZE_CLASSES[class_index];
        let slots_per_arena = ARENA_BYTES / class;
        let live_before = total_live_bytes();
        let mut pointers = Vec::new();
        for _ in 0..ARENA_SHARDS * slots_per_arena {
            let pointer = allocate(class, DEFAULT_ALIGNMENT, false);
            assert!(!pointer.is_null());
            pointers.push(pointer);
        }
        let reserved_before_failure: usize = (0..ARENA_SHARDS)
            .map(|shard| {
                ARENA_REMOTE_META[arena_id(shard, class_index)]
                    .reserved_bytes
                    .load(Ordering::Acquire)
            })
            .sum();
        assert_eq!(reserved_before_failure, ARENA_SHARDS * ARENA_BYTES);
        assert!(allocate(class, DEFAULT_ALIGNMENT, false).is_null());
        let reserved_after_failure: usize = (0..ARENA_SHARDS)
            .map(|shard| {
                ARENA_REMOTE_META[arena_id(shard, class_index)]
                    .reserved_bytes
                    .load(Ordering::Acquire)
            })
            .sum();
        assert_eq!(reserved_after_failure, reserved_before_failure);

        for pointer in pointers {
            deallocate(pointer);
        }
        for shard in 0..ARENA_SHARDS {
            assert_eq!(arena_live_bytes(shard, class_index), 0);
        }
        assert_eq!(total_live_bytes(), live_before);
        let reused = allocate(class, DEFAULT_ALIGNMENT, false);
        assert!(!reused.is_null());
        let reserved_after_reuse: usize = (0..ARENA_SHARDS)
            .map(|shard| {
                ARENA_REMOTE_META[arena_id(shard, class_index)]
                    .reserved_bytes
                    .load(Ordering::Acquire)
            })
            .sum();
        assert_eq!(reserved_after_reuse, reserved_before_failure);
        deallocate(reused);
        assert_eq!(total_live_bytes(), live_before);
    }

    #[test]
    fn extended_reallocation_honors_alignment_zeroing_and_size_prediction() {
        let _guard = TEST_ALLOCATOR_LOCK.lock().expect("allocator test lock");
        let initial = allocate(33, 64, false);
        assert!(!initial.is_null());
        // SAFETY: initial is live for 33 bytes.
        unsafe { ptr::write_bytes(initial.cast::<u8>(), 0x5a, 33) };
        let (alignment, zero) = mallocx_options(12 | 0x40).expect("supported flags");
        let grown = reallocate_with_options(initial, 4097, alignment, zero);
        assert!(!grown.is_null());
        assert_eq!(grown as usize % 4096, 0);
        assert_eq!(
            allocation_size(grown),
            allocation_usable_size_for(4097, 4096)
        );
        // SAFETY: grown is live for 4097 bytes.
        let bytes = unsafe { core::slice::from_raw_parts(grown.cast::<u8>(), 4097) };
        assert!(bytes[..33].iter().all(|byte| *byte == 0x5a));
        assert!(bytes[33..].iter().all(|byte| *byte == 0));
        deallocate(grown);
        assert!(mallocx_options(0x80).is_none());
    }

    #[test]
    fn guarded_shard_lock_recovers_after_multithreaded_fork() {
        use std::sync::Arc;
        use std::time::{Duration, Instant};

        let _test_guard = TEST_ALLOCATOR_LOCK.lock().expect("allocator test lock");
        let target_shard = thread_shard_for(current_thread_id());
        let parent_pid = current_pid();
        assert_eq!(
            GUARDED_SHARDS[target_shard]
                .owner_pid
                .load(Ordering::Acquire),
            0
        );

        let locked = Arc::new(AtomicBool::new(false));
        let release = Arc::new(AtomicBool::new(false));
        let locked_holder = Arc::clone(&locked);
        let release_holder = Arc::clone(&release);

        let holder = std::thread::spawn(move || {
            let _shard_guard = GUARDED_SHARDS[target_shard].lock();
            locked_holder.store(true, Ordering::Release);
            while !release_holder.load(Ordering::Acquire) {
                std::thread::yield_now();
            }
        });

        while !locked.load(Ordering::Acquire) {
            std::thread::yield_now();
        }
        assert_eq!(
            GUARDED_SHARDS[target_shard]
                .owner_pid
                .load(Ordering::Acquire),
            parent_pid
        );

        // SAFETY: child executes only allocator primitives and _exit().
        let child = unsafe { libc::fork() };
        assert!(child >= 0, "fork failed");
        if child == 0 {
            // SAFETY: alarm bounds child execution against deadlock.
            unsafe { libc::alarm(5) };
            let child_pid = current_pid();
            let inherited = GUARDED_SHARDS[target_shard]
                .owner_pid
                .load(Ordering::Acquire);
            if inherited != parent_pid || inherited == child_pid {
                // SAFETY: immediate termination in forked child.
                unsafe { libc::_exit(2) };
            }
            let ptr = allocate(65536, 4096, true);
            if ptr.is_null() {
                // SAFETY: immediate termination in forked child.
                unsafe { libc::_exit(3) };
            }
            // SAFETY: ptr is live for 65536 bytes.
            unsafe {
                let slice = core::slice::from_raw_parts_mut(ptr.cast::<u8>(), 65536);
                if slice[0] != 0 || slice[65535] != 0 {
                    libc::_exit(4);
                }
                slice[0] = 0xa5;
                slice[65535] = 0x5a;
            }
            if allocation_size(ptr) != Some(65536) {
                // SAFETY: immediate termination in forked child.
                unsafe { libc::_exit(5) };
            }
            deallocate(ptr);
            if GUARDED_SHARDS[target_shard]
                .owner_pid
                .load(Ordering::Acquire)
                != 0
            {
                // SAFETY: immediate termination in forked child.
                unsafe { libc::_exit(6) };
            }
            // SAFETY: immediate termination in forked child.
            unsafe { libc::_exit(0) };
        }

        release.store(true, Ordering::Release);
        holder.join().expect("holder thread join");

        let deadline = Instant::now() + Duration::from_secs(5);
        let mut status: libc::c_int = 0;
        loop {
            // SAFETY: child is a valid child PID owned by this test.
            let waited = unsafe { libc::waitpid(child, &mut status, libc::WNOHANG) };
            if waited == child {
                break;
            }
            assert_eq!(waited, 0, "waitpid failed");
            if Instant::now() >= deadline {
                // SAFETY: reap hung child before failing the test.
                unsafe {
                    libc::kill(child, libc::SIGKILL);
                    libc::waitpid(child, &mut status, 0);
                }
                panic!("child deadlocked on inherited GuardedShard lock after fork");
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        assert!(
            libc::WIFEXITED(status) && libc::WEXITSTATUS(status) == 0,
            "child exited abnormally: raw status={status}"
        );
    }

    fn nallocx_for_test(size: usize, lg_alignment: usize) -> usize {
        let alignment = 1usize << lg_alignment;
        allocation_usable_size_for(size, alignment).unwrap_or(0)
    }
}
