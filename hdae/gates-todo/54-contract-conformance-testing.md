# Contract conformance testing

## Status

Proposed. This record has no maintainer approval or gate alignment. Its scope,
priority, and checkpoint are recommendations for maintainer review, and no
implementation is authorized by its presence in `gates-todo/`.

## Source

Contributor report on 2026-12-10 of the Alpine `apk update` failure, observed
while running the shipped Alpine and Rocky examples on an untested Ubuntu host.
Three contract gaps reached a shipped example recipe without any test failing: `connect`
rejected `AF_UNSPEC` disconnect, a musl UDP source-port `bind` to port 0 was
classified as ingress, and `select` and `lstat` were absent from catalog
version 2. The contract catalog records an `evidence` string per operation, but
nothing verifies that the named test exercises the operation, and no test
derives its assertions from a contract.

## Goal

Establish executable evidence that a compiled instance contract produces the
sandbox it describes: every operation an effective contract admits or denies is
exercised against a running instance, and every syscall a supported workload
issues is present in the catalog. Contract coverage becomes a measured property
rather than a documentation string.

## Proposed scope

- Build a workload ABI coverage check that records the syscalls a supported
  workload issues inside an instance and fails when any is absent from the
  pinned catalog or resolves to an unintended default denial.
- Cover the musl and glibc package-manager paths that exposed the gap:
  Alpine `apk update` and Rocky `dnf -y update`, plus the existing systemd
  baseline boot.
- Build a contract conformance harness that resolves a recipe through
  `resolve_recipe`, derives the expected decision for each operation in the
  effective contract, executes a probe for that operation inside the instance,
  and asserts the observed result and audit record match the prediction.
- Express probes as a reviewable static table: one entry per catalog operation
  giving valid arguments that reach the policy decision, the expected outcome
  class, and any required setup and teardown.
- Distinguish the three admitted outcome classes in assertions: host execution,
  Ginux emulation with a computed result, and mediated translation. A
  successful return is not by itself evidence of the intended class.
- Assert one matching audit record per probe when audit is enabled, so the
  recorded decision and the observed effect agree.
- Report conformance coverage as generated evidence next to
  `docs/abi-contract-coverage.md`, including the operations no probe reaches.
- Replace the catalog `evidence` string with a verified reference once probe
  coverage exists for an operation, and fail the build when a referenced test
  no longer covers it.

## Non-goals

- Do not claim complete Linux ABI conformance. The harness measures agreement
  between a contract and its instance, not agreement between Ginux and Linux.
- Do not extend the catalog in this gate beyond entries the coverage check
  proves a supported workload requires. Catalog growth and its version
  increment remain a separate approved decision.
- Do not change dispatch modes, mediation architecture, or the security
  boundary to make an operation easier to probe.
- Do not weaken an existing assertion to accommodate a probe that fails.
- Do not treat generated probes as a substitute for the adversarial and fuzz
  evidence owned by the security gates.

## Completed work

- [x] Recorded the three originating defects: `AF_UNSPEC` connect
  disconnect, UDP ingress classification for a port-0 bind, and the missing
  `select` and `lstat` catalog entries. Their fixes are not on `main` and are
  not part of this proposal; each is submitted separately.
- [x] Confirmed the machine-readable inputs a harness requires already exist:
  186 catalog operations with ABI numbers and actions, `resolve_recipe`
  producing per-operation decisions, and audit records naming the policy
  source and action.

## Remaining work

- [ ] Maintainer gate alignment: confirm or amend the proposed scope,
  priority, dependencies, and human checkpoint before implementation begins.
- [ ] Open the dedicated implementation branch once the scope is approved.
- [ ] Implement the workload ABI coverage recorder and its catalog diff.
- [ ] Run the coverage check against Alpine `apk update`, Rocky `dnf -y update`,
  and the systemd baseline, and publish the uncovered-entry report.
- [ ] Implement the conformance harness, its probe table, and the three
  outcome-class assertions.
- [ ] Populate probes for the admitted operations of each shipped example
  recipe, starting with the surfaces that produced the defects: network
  address families and ports, filesystem paths, and devices.
- [ ] Add audit-record agreement assertions.
- [ ] Generate and check in the conformance coverage report.
- [ ] Convert verified catalog `evidence` strings into checked references.
- [ ] Run the complete regression matrix.
- [ ] Human testing and acceptance of the dedicated pull request.

## Acceptance criteria

- The coverage check reports every syscall issued by each covered workload and
  fails when one is absent from the catalog or resolves to an unintended
  default denial. Running it against the pre-fix catalog must report `select`
  and `lstat`; this is the gate's regression proof.
- The conformance harness derives every expectation from `resolve_recipe`
  output. A probe that hardcodes an expected result rather than reading it
  from the resolved contract fails review.
- For each shipped example recipe, every probed operation's observed outcome
  and outcome class match the contract prediction. Any mismatch fails the
  gate; a probe may not be removed to make a row pass.
- A deny probe asserts the configured errno, not merely a nonzero result.
- Each probe produces exactly one matching audit record under enabled audit,
  with agreeing operation, policy source, action, and result.
- Probe coverage is reported as an explicit ratio of catalog operations with
  an executed probe. Unreached operations are listed with a reason rather than
  omitted.
- The three originating defects are each covered by a probe that fails against
  the pre-fix runtime: a connect with `AF_UNSPEC`, a UDP bind to port 0 under
  an `inbound = []` contract, and the `select` catalog entry.
- Catalog `evidence` references are verified for every operation with a probe;
  an unverifiable reference fails the build rather than remaining a string.
- Existing contract, instance, systemd, network, process, security, recovery,
  and multi-instance assertions remain green without weakening.
- If probe coverage cannot reach an operation, the gate records the mechanism
  that prevents it and remains partial rather than lowering the target.

## Verification plan

- `make test-contract-coverage` -> record workload syscalls, diff against the
  catalog, and fail on an uncovered or unintentionally denied entry.
- `make test-contract-conformance` -> resolve each shipped example recipe,
  execute its probes inside an instance, and fail on any prediction mismatch,
  outcome-class mismatch, or audit disagreement.
- `make contract-doc` -> regenerate catalog and conformance coverage evidence;
  `make test-contract` must fail on drift.
- Harness self-tests -> reject a hardcoded expectation, a missing audit record,
  a deny probe asserting only a nonzero result, and a silently skipped probe.
- `make test-systemd test-network test-process test-instance` -> existing
  behavioral evidence remains green.
- `make test-security test-recovery test-multi-instance` -> accepted security,
  lifecycle, and isolation properties remain intact.
- `make check test` -> static, unit, and aggregate regressions pass.

## Evidence

- Originating defects: Alpine `apk update` audit capture showing
  `GINUX_NETWORK_AUDIT: action=deny direction=ingress port=0`, the
  `emulate surface=immutable-network-address result=-1` connect rejections,
  and `operation=unknown policy-source=default-deny syscall=23 action=deny
  result=-38`.
- Existing machine-readable inputs: `crates/ginux-contract/src/lib.rs`
  catalog and `resolve_recipe`, `docs/abi-contract-coverage.md`.
- New evidence: pending implementation.

## Decisions and limitations

- Conformance is contract-relative by construction. A contract that admits an
  operation Ginux implements incorrectly still passes if the implementation
  and the contract agree; divergence from Linux remains the responsibility of
  the behavioral gates.
- The coverage check observes the syscalls a workload actually issued in one
  environment. A different libc version, kernel, or code path may issue
  others, so a passing report bounds rather than eliminates the gap class.
- Probe argument construction is hand-written and reviewable. Generated
  arguments are rejected: an argument that fails validation before reaching
  the policy decision would record false coverage.
- Catalog growth found by the coverage check is reported, not applied. Adding
  entries changes `CATALOG_VERSION` and every instance contract digest, which
  requires its own approved gate.
- The `select` and `lstat` catalog additions found while proposing this gate
  are themselves catalog growth. Whether they land before this gate, as its
  first regression case, or under a separate catalog decision is a maintainer
  decision recorded at gate alignment.
