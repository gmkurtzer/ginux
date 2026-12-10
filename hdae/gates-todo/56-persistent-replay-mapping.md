# Persistent replay mapping

## Source

Human review on 2026-12-10 of a guest-triggered instance termination. A
statically linked reproducer that faults one thread while eight siblings loop
through mediated path syscalls terminated a `selective` Rocky instance
repeatedly. Five distinct failures were ptrace requests on tasks killed out of
a handled stop. The sixth, `native shared path interrupted during private
setup`, is the documented shared-address-space fail-closed and cannot be
repaired at the call site: a dead caller cannot be driven to unmap its replay
snapshot.

The common cause is that the replay mapping is created and destroyed per call,
so every mediated path, network, and clone syscall opens windows in which task
death leaves supervisor-owned state in a live address space.

## Goal

Replace the per-call replay mapping with one immutable supervisor-written
mapping established once per address space, so a mediated call rewrites
registers only, and the death of a task during mediation leaves nothing to
unwind. Preserve the existing immutable-argument guarantee that policy and the
host kernel consume the same bytes.

## Approved scope

- Establish one shared replay region per managed address space from a
  supervisor-created `memfd`, mapped read-write in the supervisor and
  read-only in the task.
- Deliver the descriptor to the task, install the mapping, and close the
  task's descriptor so no handle to the region remains inside the instance.
- Re-establish the region on `execve`, which destroys the previous mapping.
  Inherit it across `fork` and share it across `CLONE_VM` without a second
  region.
- Retain per-task slots inside the region so concurrent tasks sharing one
  address space cannot collide, as the current snapshot-slot layout does.
- Replace per-call `mmap`/`munmap` injection and per-call tracee byte writes
  with a supervisor-side write into its own mapping of the region.
- Reduce the path, network, and clone replay state machines to the phases that
  remain once setup and teardown are no longer per call, and remove the signal
  masking that exists only to cover the injected private phases.
- Select the region address with `MAP_FIXED_NOREPLACE` and record it per
  address space, replacing the fixed `0x6000_0000_0000`, `0x6100_0000_0000`,
  and `0x6200_0000_0000` bases.
- Keep the existing tamper detection for workload `mmap`, `munmap`, `mremap`,
  and `mprotect` operations that overlap the region.
- Land the already-written kill-race recovery for the balanced supervisor as
  part of or before this gate, and re-evaluate which of its call-site
  conversions remain necessary once per-call teardown is gone.

## Non-goals

- Do not weaken the immutable-argument guarantee. Policy and the host kernel
  must still consume the same supervisor-owned bytes, and a task must not be
  able to obtain write access to the region.
- Do not remove the shared-address-space fail-closed check in this gate while
  any path still creates per-call state; it may only be retired for paths that
  no longer create state to orphan.
- Do not change the contract, dispatch modes, catalog, or security boundary.
- Do not move mediated operations to supervisor-performed execution
  (`ADDFD`, `pidfd_getfd`) in this gate. That is a separate architecture
  decision; this gate only removes per-call mapping setup and teardown.
- Do not treat the measured syscall reduction as a Gate 11 performance claim.

## Completed work

- [x] Characterized the current protocol: `snapshot` copies caller strings
  word by word into supervisor memory, `Phase::Map` injects `mmap`,
  `mapped` writes the bytes and repoints arguments, `Phase::Call` runs the
  real syscall, `Phase::Unmap` injects `munmap`, and `restore` reinstates the
  caller frame, rewinding `rip` over the two-byte `syscall` instruction at
  each transition.
- [x] Confirmed the reproducer terminates a `selective` instance and that six
  recovered `killed-in-stop` tasks preceded the fail-closed termination.
- [x] Verified on Linux 6.8 that a read-only duplicate of a `memfd` gives the
  required properties: supervisor writes are immediately visible through the
  read-only mapping, while `mprotect(PROT_WRITE)`, re-`mmap` writable, and
  `write()` through the descriptor are all denied.

## Remaining work

- [ ] Implement per-address-space region creation, delivery, installation, and
  descriptor close.
- [ ] Implement re-establishment on exec and inheritance across fork and
  `CLONE_VM`.
- [ ] Implement supervisor-side slot writes and per-task slot assignment.
- [ ] Reduce the path, network, and clone state machines and remove the
  now-unnecessary private-phase signal masking.
- [ ] Implement per-address-space region placement and its collision handling.
- [ ] Add the guest-crash regression fixture and its test target.
- [ ] Re-evaluate and document which kill-race call-site conversions remain
  required.
- [ ] Run the complete regression matrix.
- [ ] Human testing and acceptance of the dedicated pull request.

## Acceptance criteria

- The reproducer survives: a managed process that faults or aborts, with and
  without sibling threads looping through mediated path syscalls, terminates
  only itself. The instance stays running and its other tasks continue. This
  is checked in as a fixture and run in a loop, not as a single invocation.
- A mediated path, network, or clone syscall injects no `mmap` or `munmap`.
  The audit record for one mediated call shows the caller's single syscall.
- A task cannot obtain write access to the region. Tests assert that
  `mprotect` to writable, a writable re-`mmap`, and a `write` through any
  inherited descriptor all fail, and that no descriptor for the region remains
  open in the task after installation.
- Policy and the host kernel consume identical bytes under concurrent
  mutation: the existing argument-race evidence in `make test-fs-races` passes
  unchanged, with a sibling thread rewriting the caller's buffer during the
  call.
- Concurrent mediated calls from several tasks sharing one address space use
  distinct slots and do not observe each other's bytes.
- The region is re-established across `execve` and inherited across `fork`
  and `CLONE_VM`, including a workload that execs while siblings are mid-call.
- A workload linked to occupy the chosen region address is detected and
  handled rather than silently colliding; the existing clone-collision fixture
  continues to pass.
- Killing a task at each remaining mediation stop leaves no supervisor-owned
  mapping in a surviving address space and does not fail the instance.
- `docs/security-boundary.md` and `docs/filesystem-mediation.md` are updated
  to describe the retained guarantee and any narrowed fail-closed case, in the
  same change that narrows it.
- Existing contract, instance, filesystem, systemd, network, process,
  security, recovery, and multi-instance assertions remain green without
  weakening.

## Verification plan

- New `make test-guest-crash` -> run the fault and abort reproducer, with and
  without concurrent mediated-syscall siblings, in a loop; fail if the
  instance terminates or any task is left unreaped.
- New region self-tests -> reject a writable task mapping, a retained task
  descriptor, a slot collision between concurrent tasks, a missing
  re-establishment after exec, and a silent address collision.
- `make test-fs-races test-fs-mutations test-fs-descriptors` -> the immutable
  argument guarantee holds under concurrent mutation.
- `make test-vfs test-native-vfs test-fs-special test-fs-indirect-io
  test-fs-faults` -> filesystem mediation behavior is unchanged.
- `make test-process test-process-native test-launch
  test-native-supervision` -> clone, exec, signal, and supervision semantics
  are unchanged.
- `make test-network test-systemd test-multi-instance` -> network replay and
  instance behavior are unchanged.
- `make test-security test-recovery fuzz-security` -> accepted security and
  lifecycle properties remain intact.
- `make bench` -> report the change in mediated-call cost; a regression beyond
  the accepted budget fails the gate even though improvement is not claimed.
- `make check test` -> static, unit, and aggregate regressions pass.

## Evidence

- Reproducer and captured terminations: `native path snapshot write failed`,
  `native path snapshot denial failed`, `native register read failed` on both
  the entry and exit paths, `native mediated syscall failed`, and
  `native shared path interrupted during private setup`, the last preceded by
  six recovered `GINUX_NATIVE: killed-in-stop` records.
- Current protocol: `crates/ginux-init/src/native_path.rs`,
  `native_network.rs`, `native_clone.rs`, and their driver in
  `crates/ginux-init/src/main.rs`.
- Read-only `memfd` property check on Linux 6.8, recorded above.
- New evidence: pending implementation.

## Decisions and limitations

- This gate removes per-call setup and teardown; it does not remove register
  rewriting. A task can still be killed between the entry and exit stops. The
  difference is that nothing is left to unwind, so that death drops one task
  instead of failing the instance.
- The immutability guarantee moves from a protocol the supervisor must keep
  driving to a kernel-enforced file permission. This is a simplification, but
  it concentrates the guarantee in the correctness of region creation and
  descriptor handling, which the acceptance tests must cover directly.
- A persistent region is readable by the workload for the lifetime of the
  address space, where today it exists only during a call. The contents are
  the workload's own arguments in its own address space, so this adds no
  disclosure, but the longer lifetime is a deliberate accepted change.
- Supervisor-performed execution would remove the shared buffer entirely for
  operations the supervisor can complete on the task's behalf. It is
  deliberately out of scope here so that this gate stays a contained change
  with a direct before/after test.
- The guest-triggered instance termination is an availability defect reachable
  by unprivileged code inside an instance. Until this gate lands, that
  limitation belongs in `docs/security-boundary.md` regardless of when the
  fix is scheduled.
