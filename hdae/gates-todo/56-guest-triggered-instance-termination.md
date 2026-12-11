# Guest-triggered instance termination

## Status

Proposed. This record has no maintainer approval or gate alignment, and no
repair architecture is selected. The first deliverable is the preserved
reproducer and a bounded deterministic regression; the maintainer then decides
priority and approves the architecture and checkpoint. No implementation is
authorized by this record's presence in `gates-todo/`.

## Source

Contributor report on 2026-12-10 of a guest-triggered instance termination,
observed while running the shipped Rocky example on an untested Ubuntu host.
A statically linked reproducer, now checked in as
`tests/fixtures/guest-crash-fixture.c`, faults one thread while eight siblings
loop through mediated path syscalls. Run repeatedly in its `race` mode, it
terminated a `selective` Rocky instance. Five distinct failures were ptrace
requests on tasks killed out of a handled stop. The sixth,
`native shared path interrupted during private setup`, is the documented
shared-address-space fail-closed and cannot be repaired at the call site: a
dead caller cannot be driven to unmap its replay snapshot.

The defect is reachable by unprivileged code inside an instance and affects
`selective`, the default dispatch mode.

## Goal

The death of a managed task during mediation terminates only that task. The
instance stays running and its other tasks continue, and the existing
immutable-argument guarantee that policy and the host kernel consume the same
bytes is preserved. The repair architecture is selected from deterministic
regression evidence and explicit security review, not assumed in advance.

## Proposed scope

Evidence, before any architecture is selected:

- Preserve the reproducer as a checked-in fixture with its build and run
  instructions.
- Build a bounded deterministic regression that kills the caller, and
  separately a sibling sharing its address space, at each mediation stop of
  the path, network, and clone lanes: snapshot, mapping setup, the mediated
  call, mapping teardown, and frame restore. Each case has a fixed iteration
  count and timeout and asserts that the instance survives and no task is left
  unreaped. The regression must fail on current `main` at the stops that
  terminate the instance, and records which stops those are.
- Keep the timing-dependent `race` reproducer as a bounded supplementary loop,
  not as the gate's proof.
- Record the availability limitation in `docs/security-boundary.md` as soon as
  the regression confirms it, independently of when a fix is scheduled.

Architecture decision, after the evidence exists:

- Evaluate at least these candidates against the regression and record the
  maintainer's selection:
  - Call-site kill-race recovery in the supervisor. It repairs the five
    ptrace-request failures but cannot repair the shared-address-space
    fail-closed, because a dead caller cannot unmap its snapshot.
  - A persistent replay region per address space: one supervisor-written,
    task-read-only `memfd` mapping that removes per-call `mmap`/`munmap`
    injection so task death leaves nothing to unwind.
  - Supervisor-performed execution (`SECCOMP_IOCTL_NOTIF_ADDFD`,
    `pidfd_getfd`) for operations the supervisor can complete on the task's
    behalf, removing the shared buffer for those operations.
- Subject the selected architecture to explicit security review before
  implementation. For the persistent region this review must cover at least:
  - the lifetime-long readable region, which today exists only during a call;
  - descriptor and bootstrap authority: how the `memfd` is created and
    delivered, whether the task ever holds a writable descriptor or mapping,
    how sealing removes that authority, and that no descriptor remains in the
    task after installation;
  - re-establishment on `execve`, inheritance across `fork`, and sharing
    across `CLONE_VM`;
  - region placement and collision handling, replacing the fixed replay
    bases;
  - interaction with the existing tamper detection for workload `mmap`,
    `munmap`, `mremap`, and `mprotect` operations that overlap the region.

Implementation, only after the architecture is approved:

- Implement the selected architecture on a dedicated branch, narrow the
  shared-address-space fail-closed only for paths that no longer create state
  to orphan, and update the security documentation in the same change.

## Non-goals

- Do not select or implement a repair architecture before the deterministic
  regression exists and the maintainer approves the selection.
- Do not weaken the immutable-argument guarantee. Policy and the host kernel
  must still consume the same supervisor-owned bytes, and a task must not be
  able to obtain write access to them.
- Do not remove the shared-address-space fail-closed check while any path
  still creates per-call state that a task death can orphan.
- Do not change the contract, dispatch modes, or catalog.
- Do not treat any measured syscall reduction as a Gate 11 performance claim.

## Completed work

- [x] Checked in the reproducer as `tests/fixtures/guest-crash-fixture.c`.
  It builds with `-static -Wall -Wextra -Werror` and, run natively, each mode
  terminates by `SIGSEGV` or `SIGABRT` as intended.
- [x] Characterized the current protocol: `snapshot` copies caller strings
  word by word into supervisor memory, `Phase::Map` injects `mmap`,
  `mapped` writes the bytes and repoints arguments, `Phase::Call` runs the
  real syscall, `Phase::Unmap` injects `munmap`, and `restore` reinstates the
  caller frame, rewinding `rip` over the two-byte `syscall` instruction at
  each transition.
- [x] Observed the reproducer terminate a `selective` instance, with six
  recovered `killed-in-stop` tasks preceding the fail-closed termination.

## Remaining work

- [ ] Maintainer gate alignment: confirm priority and the evidence-first
  scope.
- [ ] Implement the bounded deterministic kill-at-stop regression and its make
  target, and record which stops terminate the instance on current `main`.
- [ ] Record the availability limitation in `docs/security-boundary.md`.
- [ ] Evaluate the candidate architectures against the regression and present
  them for a maintainer architecture decision.
- [ ] Complete the security review of the selected architecture.
- [ ] Implement the selected architecture on a dedicated branch.
- [ ] Run the complete regression matrix.
- [ ] Human testing and acceptance of the dedicated pull request.

## Acceptance criteria

- The deterministic regression is checked in, bounded in iterations and
  time, and fails on current `main` at each stop that terminates the
  instance. A regression that cannot reproduce the defect on `main` is not
  evidence for a fix.
- After the fix, a managed process that faults or aborts at any mediation
  stop, with and without siblings in mediated calls, terminates only itself.
  The instance stays running, its other tasks continue, and no task is left
  unreaped.
- Killing a task at each mediation stop leaves no supervisor-owned state in a
  surviving address space.
- Policy and the host kernel consume identical bytes under concurrent
  mutation: the existing argument-race evidence in `make test-fs-races` passes
  unchanged.
- The selected architecture's security review is recorded, and every
  property it identifies has a direct test. For a persistent region this
  includes that a task cannot obtain write access through `mprotect`, a
  writable re-`mmap`, or a descriptor, and that no region descriptor remains
  open in the task.
- `docs/security-boundary.md` describes the limitation until the fix lands and
  the retained guarantee and any narrowed fail-closed case afterwards, updated
  in the same change that narrows it.
- Existing contract, instance, filesystem, systemd, network, process,
  security, recovery, and multi-instance assertions remain green without
  weakening.

## Verification plan

- New `make test-guest-crash` -> run the deterministic kill-at-stop schedule
  for the path, network, and clone lanes, then the bounded `race` loop; fail
  if the instance terminates or any task is left unreaped.
- Architecture-specific self-tests defined by the security review.
- `make test-fs-races test-fs-mutations test-fs-descriptors` -> the immutable
  argument guarantee holds under concurrent mutation.
- `make test-vfs test-native-vfs test-fs-special test-fs-indirect-io
  test-fs-faults` -> filesystem mediation behavior is unchanged.
- `make test-process test-process-native test-launch
  test-native-supervision test-tracee-kill` -> clone, exec, signal, and
  supervision semantics are unchanged.
- `make test-network test-systemd test-multi-instance` -> network replay and
  instance behavior are unchanged.
- `make test-security test-recovery fuzz-security` -> accepted security and
  lifecycle properties remain intact.
- `make bench` -> report the change in mediated-call cost.
- `make check test` -> static, unit, and aggregate regressions pass.

## Evidence

- Reproducer: `tests/fixtures/guest-crash-fixture.c`.
- Captured terminations: `native path snapshot write failed`,
  `native path snapshot denial failed`, `native register read failed` on both
  the entry and exit paths, `native mediated syscall failed`, and
  `native shared path interrupted during private setup`, the last preceded by
  six recovered `GINUX_NATIVE: killed-in-stop` records.
- Current protocol: `crates/ginux-init/src/native_path.rs`,
  `native_network.rs`, `native_clone.rs`, and their driver in
  `crates/ginux-init/src/main.rs`.
- Candidate input, not a design decision: on Linux 6.8 a read-only duplicate
  of a `memfd` kept supervisor writes visible while denying
  `mprotect(PROT_WRITE)`, a writable re-`mmap`, and `write()` through the
  descriptor. This external property check informs the persistent-region
  candidate and does not substitute for its security review.
- Deterministic regression evidence: pending.

## Decisions and limitations

- Until a fix lands, unprivileged code inside an instance can terminate the
  instance in the default `selective` dispatch mode. This is an availability
  defect, not a confidentiality or integrity one: the observed terminations
  are the supervisor failing closed.
- The `race` reproducer is timing dependent. It demonstrates the defect but
  cannot prove its absence; only the deterministic schedule can.
- No architecture is selected. Each candidate has a different security
  trade-off: call-site recovery leaves the shared-address-space fail-closed in
  place; a persistent region adds a lifetime-long readable mapping and new
  descriptor bootstrap authority; supervisor-performed execution changes which
  process performs the host operation.
