# Contract recording mode

## Status

Proposed. This record has no maintainer approval or gate alignment. Adding a
new permissive dispatch mode and operator commands is a product and
architecture decision that belongs to the maintainer; the scope, command
names, and checkpoint below are recommendations, and no implementation is
authorized by this record's presence in `gates-todo/`.

## Source

Contributor proposal on 2026-12-10. Authoring a contract for a new workload
currently requires reading its source or discovering each denial by running it
and inspecting audit records. The shipped examples were written by hand, and
the Alpine recipe's gaps were found only when `apk update` failed. An operator
needs a supported way to observe a trusted workload and obtain a contract draft
from what it actually did.

## Goal

Add a recording mode that runs an application or container image under maximal
permission with complete observation, and emits a reviewable candidate instance
recipe describing the operations the workload performed. The operator reviews
and accepts the draft; recording never produces an applied contract on its own.

## Proposed scope

- Add a recording dispatch mode that routes every syscall through the Ginux
  userspace decision path, as paranoid dispatch does, with a permissive policy
  that admits each operation the catalog can express and records it.
- Keep operations the catalog marks denied or out of scope denied while
  recording. An operation that can never appear in a contract is recorded as a
  refusal, not granted.
- Record the observed operation set for every surface the recipe covers:
  syscalls, filesystem paths, network protocol and ports, devices, privilege
  changes, process operations, and synthetic kernel views.
- Write records to a dedicated recording sink, separate from the bounded
  security audit, with an explicit operator-visible quota on record count and
  host storage. The quota has a documented default and maximum and is validated
  before the session starts, so a session can never consume unbounded host
  storage.
- Apply backpressure when the sink cannot accept a record: the recorded task
  stays stopped in the supervisor until the record is durably accepted, so no
  operation proceeds unrecorded.
- Fail-stop when complete recording cannot be guaranteed. Quota exhaustion,
  a sink write failure, a lost tracing event, or a backpressure timeout ends
  the session with a stated reason, terminates the recorded workload, and
  emits no candidate recipe. A partial record set is retained only as
  diagnostic output that `ginux validate` and `ginux import` reject.
- Generalize concrete observations into contract selectors through a
  reviewable, documented aggregation step: observed paths to directory
  prefixes at component boundaries, observed ports to port rules, observed
  syscalls to catalog operations.
- Report, alongside every generated rule, the observations that produced it so
  an operator can judge each grant.
- Support merging several recording sessions of the same workload into one
  candidate, and report whether the observed operation set is still growing or
  has stabilized across sessions.
- Accept an OCI image or an existing instance as the recording subject, using
  the existing verified image acquisition path.
- Emit a complete, self-contained candidate recipe that `ginux validate` and
  `ginux inspect` accept, marked with its recording provenance.
- Add the operator commands, following the existing command model:
  `ginux record NAME` to run a recording session, `ginux record-report NAME`
  to show coverage and stabilization, and a documented path from a candidate
  recipe to `ginux import`.

## Non-goals

- Do not apply a generated contract automatically. A candidate recipe is an
  input to human review and to `ginux import`, never an installed instance
  contract.
- Do not present recording mode as a supported production runtime. It is an
  authoring tool: it grants broadly by design and carries paranoid dispatch's
  performance cost.
- Do not claim a generated contract is complete. It describes one or more
  observed executions, not every path the workload can take.
- Do not record a workload of unknown provenance and present the result as a
  safe contract. A compromised workload's actions would become grants.
- Do not weaken, bypass, or add exceptions to the mediation path to make
  recording cheaper or more complete.
- Do not extend the catalog in this gate. An operation the catalog cannot
  express is reported as unrepresentable, not invented.

## Completed work

- [x] Established that observation requires mediation: a workload run with no
  Ginux interception produces no records, so recording mode is maximally
  permissive dispatch, not absent dispatch.
- [x] Identified the bounded security audit as unsuitable as a recording sink.
  A live `dnf -y update` capture reported `GINUX_AUDIT_DROPPED` rising to
  65536 dropped records against an 8192 limit.

## Remaining work

- [ ] Maintainer gate alignment: decide whether recording mode is in product
  scope and, if so, confirm or amend the dispatch-mode semantics, command
  names, sink quota defaults, priority, dependencies, and human checkpoint
  before implementation begins.
- [ ] Open the dedicated implementation branch once the scope is approved.
- [ ] Implement the recording dispatch mode and its permissive policy.
- [ ] Implement the bounded recording sink, its quota validation and
  accounting, backpressure, and fail-stop behavior.
- [ ] Implement per-surface observation capture.
- [ ] Implement the aggregation step and its provenance reporting.
- [ ] Implement session merging and the stabilization report.
- [ ] Implement candidate recipe emission with recording provenance.
- [ ] Add `ginux record` and `ginux record-report` with help, validation, and
  command-model documentation.
- [ ] Record the shipped example workloads and compare each generated
  candidate against the hand-written recipe.
- [ ] Run the complete regression matrix.
- [ ] Human testing and acceptance of the dedicated pull request.

## Acceptance criteria

- A recording session of each shipped example workload produces a candidate
  recipe that `ginux validate` accepts and that boots the same workload to the
  same documented readiness marker.
- Recording Alpine `apk update` produces a candidate whose network rules admit
  the operations the hand-written recipe denied, including the UDP source-port
  bind, demonstrating the gate's motivating case.
- Each generated rule reports the observations that produced it. A rule
  without provenance fails the gate.
- No recording session drops a record. Quota exhaustion, a sink write
  failure, or a backpressure timeout fails the session with a stated reason,
  terminates the workload, and emits no candidate recipe rather than a
  narrowed contract.
- Recording cannot exhaust host storage: a session's sink usage never exceeds
  its validated quota, and a workload that generates records faster than the
  sink drains is held by backpressure, not buffered without limit.
- Operations the catalog marks denied or out of scope are refused during
  recording and never appear in a candidate recipe.
- An operation the catalog cannot express is reported as unrepresentable, with
  the observation that produced it, and the session reports partial coverage
  rather than silently omitting it.
- The stabilization report distinguishes a still-growing observation set from
  one unchanged across at least three sessions, and a candidate generated from
  a still-growing set is labeled as such.
- Merging sessions is order-independent: the same set of sessions produces the
  same candidate regardless of merge order.
- A generated candidate is never written to instance state by the recording
  path itself; applying it requires an explicit operator `import`.
- Comparing each generated candidate against its hand-written counterpart
  reports the grants recording added and omitted, and the gate records why for
  each difference.
- Existing contract, instance, systemd, network, process, security, recovery,
  and multi-instance assertions remain green without weakening.

## Verification plan

- `make test-contract-record` -> record each shipped example workload, emit
  candidates, validate them, and boot each candidate to its readiness marker.
- Recorder self-tests -> reject a dropped record, a candidate emitted after
  quota exhaustion or sink failure, sink usage beyond the quota, a rule
  without provenance,
  an order-dependent merge, a granted out-of-scope operation, and a candidate
  emitted directly into instance state.
- `make test-contract-record-report` -> stabilization and coverage reporting,
  including the still-growing and unrepresentable cases.
- `make test-contract-conformance` (Gate 54) -> a generated candidate passes
  conformance against the instance it was recorded from.
- `make test-systemd test-network test-process test-instance` -> existing
  behavioral evidence remains green.
- `make test-security test-recovery test-multi-instance` -> accepted security,
  lifecycle, and isolation properties remain intact.
- `make check test` -> static, unit, and aggregate regressions pass.

## Evidence

- Motivating observations: the Alpine `apk update` denial capture
  (`GINUX_NETWORK_AUDIT: action=deny direction=ingress port=0`) and the
  `dnf -y update` audit drop capture (`GINUX_AUDIT_DROPPED ... dropped=65536`).
- Existing inputs: the pinned catalog and `resolve_recipe` in
  `crates/ginux-contract/src/lib.rs`, per-surface audit records emitted by the
  native runtime, and the verified OCI acquisition path.
- New evidence: pending implementation.

## Decisions and limitations

- A generated contract is under-approximate by construction. It admits what
  was observed; an unexercised error path, maintenance task, or rare branch
  produces a denial the operator meets later. This is the known failure mode
  of observation-derived policy and is the reason human review is mandatory
  and automatic application is prohibited.
- Recording inverts the trust direction. The workload runs with broad
  permission and its behavior becomes policy, so a session is only as
  trustworthy as the workload and the environment it ran in. The documentation
  must state that recording an untrusted workload encodes its actions as
  grants.
- Aggregation is a judgment, not a derivation. Generalizing an observed path
  to a directory prefix grants more than was observed; keeping the exact path
  produces a brittle contract. The chosen rule is documented and reviewable
  rather than presented as correct.
- The sink is bounded deliberately. An unbounded sink would let a recorded
  workload turn its own syscall volume into host storage consumption, which
  conflicts with Ginux's bounded-resource and fail-closed invariants. The cost
  is that a workload whose complete record exceeds the quota cannot be
  recorded in one session; the operator raises the quota within its maximum
  or records a narrower workload, and never receives a silently narrowed
  candidate.
- Recording mode carries paranoid dispatch's cost. Gate 11 measured
  paranoid thread-yield at 0.028x to 0.037x native, so a recording session is
  not a performance-representative run.
- Proposed Gate 54 and this gate are complementary and share machinery: Gate 54's
  workload ABI coverage recorder observes the same operations this gate
  aggregates, and Gate 54's conformance harness is the check that a generated
  candidate delivers the sandbox it describes. Implementation order should
  keep one observation path rather than two.
