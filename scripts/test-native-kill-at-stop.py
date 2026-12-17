#!/usr/bin/env python3
"""Deterministically kill a managed task at each ptrace request Ginux makes on it (Linux/root).

A managed task can die while Ginux holds one of its stops: a sibling's fatal
signal or exit_group SIGKILLs every thread of the group even while the tracer
has the stop in hand, and every later ptrace request on the dead task fails
with ESRCH. Such a death must end that task only. The instance must keep
running, its init must reap the victim, and no supervisor-owned replay mapping
may remain in an address space that outlives the victim.

Trace only Ginux, never its children: Ginux remains their ptracer. For each
lane, shape, and dispatch mode, a profiling run releases the fixture's caller
into its one mediated call and records the ptrace requests Ginux makes on it
(and process_vm_readv/writev it aims at it). Each later run holds Ginux at the
entry of one of those requests, SIGKILLs the victim, waits until the caller is
dead, and lets Ginux make the request. Each request kind is one hold point per
stop, so a word-by-word copy counts once. No test hook, timing-based race, or
replacement runtime is used.

The SIGKILL comes from outside, but a held stop sees the same thing when a
sibling's exit_group kills it. As a supplementary, timing-dependent check the
fixture's race scenario does exactly that, untraced: a thread group's threads
loop in getppid while its leader calls exit_group. Every such instance must
survive.

A run passes when Ginux exits 0, init reports the victim killed by SIGKILL,
init's own mediated open still succeeds, and no replay mapping is left in
init's address space. Outcomes listed in KNOWN and KNOWN_ORPHANS are reported
as known limitations unless --strict is given; any other termination, hang, or
leftover mapping fails the test.

Usage (as root): test-native-kill-at-stop.py <ginux> <kill-at-stop fixture>
    [--lane L]... [--shape S]... [--dispatch D]... [--every] [--strict] [--race N]

KILL_AT_STOP_BOUND sets the per-run bound in seconds (default 30), and
KILL_AT_STOP_DEBUG=1 prints the process tree of a run that exceeds it.
"""
import argparse
import ctypes
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

LANES = ("entry", "exit", "path", "unix", "clone3")
SHAPES = ("process", "thread", "vfork")
DISPATCHES = ("paranoid", "selective")

# Fail-closed checks kept on purpose while replay snapshots are created per
# call: a dead caller cannot be driven to unmap its snapshot (see the
# availability limitation in docs/security-boundary.md). They stay visible in
# the report and fail the test under --strict.
KNOWN = {
    "native shared path interrupted during private setup": {"thread"},
    "native clone interrupted during private setup": set(SHAPES),
    # The parent's fork, vfork or clone event names the new child. A parent
    # killed out of that stop leaves a child Ginux cannot register, so the
    # failed read still fails closed.
    "native child event read failed": set(SHAPES),
}

# A vfork child shares init's address space while init stays blocked, but
# Ginux tracks it as a private task, so a replay snapshot it dies holding stays
# mapped in init. The mapping is read-only and its slot is never reused.
KNOWN_ORPHANS = {
    "path": {"vfork"},
    "unix": {"vfork"},
}

# Replay mapping ranges: clone (0x6000_...), network (0x6100_...), and path
# (0x6200_...) snapshots. A survivor must not keep one after the victim dies.
REPLAY_RANGES = (0x6000_0000_0000, 0x6300_0000_0000)

REQUESTS = {
    1: "PEEKTEXT", 2: "PEEKDATA", 3: "PEEKUSER", 4: "POKETEXT", 5: "POKEDATA",
    7: "CONT", 8: "KILL", 9: "SINGLESTEP", 12: "GETREGS", 13: "SETREGS",
    24: "SYSCALL", 0x4200: "SETOPTIONS", 0x4201: "GETEVENTMSG",
    0x4202: "GETSIGINFO", 0x4203: "SETSIGINFO", 0x4204: "GETREGSET",
    0x4205: "SETREGSET", 0x4207: "INTERRUPT", 0x420a: "GETSIGMASK",
    0x420b: "SETSIGMASK", 0x420e: "GET_SYSCALL_INFO",
}
SYS_PTRACE, SYS_WAIT4, SYS_VM_READV, SYS_VM_WRITEV = 101, 61, 310, 311
RELEASE, READY, REAPED, INSPECTED = range(4)


class Regs(ctypes.Structure):
    _fields_ = [(name, ctypes.c_ulonglong) for name in (
        "r15 r14 r13 r12 rbp rbx r11 r10 r9 r8 rax rcx rdx rsi rdi orig_rax "
        "rip cs eflags rsp ss fs_base gs_base ds es fs gs").split()]


libc = ctypes.CDLL(None, use_errno=True)
libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p]
libc.ptrace.restype = ctypes.c_long


def ptrace(request, pid, address=0, data=0):
    ctypes.set_errno(0)
    value = libc.ptrace(request, pid, address, data)
    if value == -1 and ctypes.get_errno():
        raise OSError(ctypes.get_errno(), f"ptrace {request}")
    return value


def task_state(tgid, tid):
    try:
        stat = Path(f"/proc/{tgid}/task/{tid}/stat").read_text()
    except (FileNotFoundError, ProcessLookupError):
        return "gone"
    return stat[stat.rindex(")") + 2]


def children(pid):
    try:
        return [int(child) for child in
                Path(f"/proc/{pid}/task/{pid}/children").read_text().split()]
    except (FileNotFoundError, ProcessLookupError):
        return []


def comm(pid):
    try:
        return Path(f"/proc/{pid}/comm").read_text().strip()
    except (FileNotFoundError, ProcessLookupError):
        return ""


def dump_tree(pid, depth=0):
    for tid in sorted(os.listdir(f"/proc/{pid}/task")):
        try:
            stat = Path(f"/proc/{pid}/task/{tid}/stat").read_text()
            call = Path(f"/proc/{pid}/task/{tid}/syscall").read_text().split()[:3]
        except OSError:
            continue
        state = stat[stat.rindex(")") + 2]
        print("  " * depth + f"{pid}/{tid} {comm(pid)} state={state} syscall={call}")
    for child in children(pid):
        dump_tree(child, depth + 1)


def stop_kind(status):
    signal_number = (status >> 8) & 0xff
    event = (status >> 16) & 0xff
    if signal_number == (signal.SIGTRAP | 0x80):
        return "syscall"
    if signal_number == signal.SIGTRAP and event == 7:
        return "seccomp"
    if signal_number == signal.SIGTRAP and event:
        return f"event{event}"
    return f"signal{signal_number}"


class Case:
    def __init__(self, work, lane, shape, dispatch):
        self.work, self.lane, self.shape, self.dispatch = work, lane, shape, dispatch
        self.root = work / "root"
        self.config = work / f"{dispatch}-{'shared' if lane == 'unix' else 'none'}.toml"

    @property
    def name(self):
        return f"{self.lane}-{self.shape}/{self.dispatch}"

    def run(self, hold=None):
        """Run the fixture once. `hold` is the 1-based index of the request on
        the caller at which the victim is killed, or None to profile."""
        (self.root / "scenario").write_text(f"{self.lane}-{self.shape}")
        gate_path = self.root / "gate"
        gate_path.write_bytes(bytes(4096))
        gate_path.chmod(0o666)
        gate = os.open(gate_path, os.O_RDWR)
        read_fd, write_fd = os.pipe()
        pid = os.fork()
        if pid == 0:
            os.close(read_fd)
            os.dup2(write_fd, 1)
            os.dup2(write_fd, 2)
            os.close(write_fd)
            if libc.ptrace(0, 0, 0, 0) < 0:
                os._exit(125)
            os.kill(os.getpid(), signal.SIGSTOP)
            os.execv(self.work / "ginux", [str(self.work / "ginux"), "native",
                                           str(self.config), str(self.root), "configured"])
        os.close(write_fd)
        os.set_blocking(read_fd, False)
        output = bytearray()
        result = {"requests": [], "killed": None, "orphan": None, "status": None}
        init = victim = caller = None
        released = inspected = complete = False
        count = 0
        stops = 0
        current_stop = "none"
        pending_wait = None

        def drain():
            while True:
                try:
                    data = os.read(read_fd, 65536)
                except BlockingIOError:
                    break
                if not data:
                    break
                output.extend(data)

        def cell(index):
            return os.pread(gate, 1, index)[0]

        def service():
            nonlocal init, victim, caller, released, inspected
            if not released and cell(READY):
                init = init or next((child for child in children(pid)
                                     if comm(child) == "bash"), None)
                victims = [child for child in children(init) if comm(child) == "bash"]
                if len(victims) != 1:
                    raise RuntimeError(f"expected one victim under init, got {victims}")
                victim = victims[0]
                tasks = sorted(int(task) for task in os.listdir(f"/proc/{victim}/task"))
                callers = [task for task in tasks if task != victim] \
                    if self.shape == "thread" else tasks
                if len(callers) != 1:
                    raise RuntimeError(f"expected one caller in {victim}, got {tasks}")
                caller = callers[0]
                os.pwrite(gate, b"\x01", RELEASE)
                released = True
            if released and not inspected and cell(REAPED):
                for line in Path(f"/proc/{init}/maps").read_text().splitlines():
                    start, end = (int(part, 16) for part in line.split()[0].split("-"))
                    if start < REPLAY_RANGES[1] and end > REPLAY_RANGES[0]:
                        result["orphan"] = line
                os.pwrite(gate, b"\x01", INSPECTED)
                inspected = True

        def expired(_signal, _frame):
            raise TimeoutError("kill-at-stop run timed out")

        previous_alarm = signal.signal(signal.SIGALRM, expired)
        signal.setitimer(signal.ITIMER_REAL, float(os.environ.get("KILL_AT_STOP_BOUND", 30)))
        try:
            _, status = os.waitpid(pid, 0)
            if not os.WIFSTOPPED(status):
                raise RuntimeError("Ginux did not stop before exec")
            # TRACESYSGOOD, TRACEEXEC and EXITKILL; deliberately no TRACEFORK.
            ptrace(0x4200, pid, 0, 1 | 16 | (1 << 20))
            ptrace(24, pid)
            while True:
                # The fixture spins in userspace while it waits for a cell, and
                # Ginux may then block in wait4 without a stop to report, so
                # service the cells while Ginux runs as well as at its stops.
                while True:
                    waited, status = os.waitpid(pid, os.WNOHANG)
                    if waited:
                        break
                    drain()
                    service()
                    time.sleep(0.0002)
                drain()
                if os.WIFEXITED(status) or os.WIFSIGNALED(status):
                    complete = True
                    result["status"] = status
                    break
                stopped = os.WSTOPSIG(status)
                if stopped == (signal.SIGTRAP | 0x80):
                    info = ctypes.create_string_buffer(128)
                    ptrace(0x420e, pid, len(info), ctypes.addressof(info))
                    regs = Regs()
                    ptrace(12, pid, 0, ctypes.addressof(regs))
                    entry = info.raw[0] == 1
                    service()
                    if released and caller is not None and entry:
                        request = None
                        if regs.orig_rax == SYS_PTRACE and regs.rsi == caller:
                            request = REQUESTS.get(regs.rdi, hex(regs.rdi))
                        elif regs.orig_rax in (SYS_VM_READV, SYS_VM_WRITEV) and regs.rdi == caller:
                            request = "vm_readv" if regs.orig_rax == SYS_VM_READV else "vm_writev"
                        elif regs.orig_rax == SYS_WAIT4:
                            pending_wait = regs.rsi
                        if request is not None:
                            count += 1
                            result["requests"].append(f"{current_stop}:{request}")
                            if count == hold and result["killed"] is None:
                                os.kill(victim, signal.SIGKILL)
                                deadline = time.monotonic() + 5
                                while task_state(victim, caller) not in ("Z", "X", "gone"):
                                    if time.monotonic() > deadline:
                                        raise RuntimeError("the killed caller did not die")
                                    time.sleep(0.001)
                                result["killed"] = f"{current_stop}:{request}"
                    elif (released and caller is not None and not entry
                            and regs.orig_rax == SYS_WAIT4 and regs.rax == caller
                            and pending_wait):
                        # Ginux took a stop of the caller: name the next requests by it.
                        word = ptrace(2, pid, pending_wait) & 0xffffffff
                        stops += 1
                        current_stop = f"{stop_kind(word)}#{stops}"
                delivered = 0 if stopped in (signal.SIGTRAP, signal.SIGTRAP | 0x80) else stopped
                ptrace(24, pid, 0, delivered)
            drain()
        except TimeoutError:
            drain()
            result["timeout"] = True
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0)
            signal.signal(signal.SIGALRM, previous_alarm)
            if not complete and os.environ.get("KILL_AT_STOP_DEBUG"):
                dump_tree(pid)
            if not complete:
                # Kill only this fixture tree. Read identities while the traced
                # supervisor is still held, before its death releases tracing.
                for child in children(pid):
                    for grandchild in children(child):
                        try:
                            os.kill(grandchild, signal.SIGKILL)
                        except ProcessLookupError:
                            pass
                    try:
                        os.kill(child, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
            os.close(read_fd)
            os.close(gate)
        result["output"] = output.decode(errors="replace")
        result["released"] = released
        return result


def classify(case, result, hold):
    output, status = result["output"], result["status"]
    fixture = re.findall(r"GINUX_FIXTURE: [^\n]*", output)
    failed = re.search(r"GINUX_INSTANCE: failed reason=([^\n]*)", output)
    if result.get("timeout"):
        return "hang", f"no exit within the run bound; fixture reported {fixture}"
    if status is None or not os.WIFEXITED(status) or os.WEXITSTATUS(status) != 0:
        reason = failed.group(1).strip() if failed else f"Ginux status {status}"
        if case.shape in KNOWN.get(reason, ()):
            return "known", reason
        return "terminated", reason
    expected_status = 9 if hold is not None else 0
    expected = [f"GINUX_FIXTURE: victim-status={expected_status}",
                "GINUX_FIXTURE: survivor-open=1",
                "GINUX_FIXTURE: inspected=1"]
    if fixture != expected:
        return "wrong", f"fixture reported {fixture}"
    if result["orphan"]:
        detail = f"replay mapping left in init: {result['orphan']}"
        if case.shape in KNOWN_ORPHANS.get(case.lane, ()):
            return "known", detail
        return "orphan", detail
    return "survived", ""


def hold_points(requests, every):
    if every:
        return list(range(1, len(requests) + 1))
    points, seen = [], set()
    for index, request in enumerate(requests, 1):
        if request not in seen:
            seen.add(request)
            points.append(index)
    return points


def substitute(text, old, new):
    """Replace `old` with `new`, failing if the template no longer has `old`:
    a silent no-op would run every case under the wrong configuration."""
    if old not in text:
        sys.exit(f"config/instance-gate5.toml no longer contains {old!r}")
    return text.replace(old, new)


def race(work, dispatch, runs):
    """Run the untraced exit_group race `runs` times; return the failures."""
    root = work / "root"
    (root / "scenario").write_text("race-thread")
    failures = []
    for run in range(runs):
        try:
            proc = subprocess.run([str(work / "ginux"), "native", str(work / f"{dispatch}-none.toml"),
                                   str(root), "configured"], stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, timeout=30)
        except subprocess.TimeoutExpired:
            failures.append("hang")
            continue
        output = proc.stdout.decode(errors="replace")
        failed = re.search(r"GINUX_INSTANCE: failed reason=([^\n]*)", output)
        if proc.returncode != 0 or "GINUX_FIXTURE: race-status=0\n" not in output:
            failures.append(failed.group(1).strip() if failed else f"exit {proc.returncode}")
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("ginux")
    parser.add_argument("fixture")
    parser.add_argument("--lane", action="append", choices=LANES)
    parser.add_argument("--shape", action="append", choices=SHAPES)
    parser.add_argument("--dispatch", action="append", choices=DISPATCHES)
    parser.add_argument("--every", action="store_true",
                        help="hold at every request, not once per request kind and stop")
    parser.add_argument("--strict", action="store_true",
                        help="count known fail-closed limitations as failures")
    parser.add_argument("--race", type=int, default=20, metavar="N",
                        help="untraced exit_group race runs per dispatch mode (0 to skip)")
    arguments = parser.parse_args()
    if os.geteuid() != 0:
        sys.exit("usage (as root): test-native-kill-at-stop.py <ginux> <kill-at-stop fixture>")
    binary, fixture = Path(arguments.ginux).resolve(), Path(arguments.fixture).resolve()
    template = (Path(__file__).resolve().parent.parent / "config/instance-gate5.toml").read_text()
    failures, known, total = [], [], 0
    with tempfile.TemporaryDirectory(prefix="ginux-kill-at-stop-") as directory:
        work = Path(directory)
        work.chmod(0o755)
        shutil.copy2(binary, work / "ginux")
        (work / "ginux").chmod(0o755)
        root = work / "root"
        (root / "usr/bin").mkdir(parents=True)
        (root / "tmp").mkdir(mode=0o777)
        (root / "tmp").chmod(0o1777)
        shutil.copy2(fixture, root / "usr/bin/bash")
        (root / "usr/bin/bash").chmod(0o755)
        (root / "kill-at-stop-target").write_text("target\n")
        base = substitute(template, 'init = "/bin/bash"', 'init = "/usr/bin/bash"')
        for dispatch in DISPATCHES:
            for network in ("none", "shared"):
                text = substitute(base, 'control = "paranoid"', f'control = "{dispatch}"')
                text = substitute(text, '[network]\nbackend = "none"',
                                  f'[network]\nbackend = "{network}"')
                (work / f"{dispatch}-{network}.toml").write_text(text + """
[contract.filesystem]
read = ["/"]
write = ["/"]
create = ["/"]
[contract.kernel]
proc_read = ["/"]
sys_read = ["/"]
""")
        for dispatch in arguments.dispatch or DISPATCHES:
            if arguments.race:
                lost = race(work, dispatch, arguments.race)
                if lost:
                    failures.append(f"race/{dispatch}: {len(lost)} of {arguments.race} terminated")
                    print(f"FAIL race/{dispatch}: {len(lost)} of {arguments.race} instances "
                          f"ended with their thread group's exit_group: {sorted(set(lost))}")
                else:
                    print(f"PASS race/{dispatch}: {arguments.race} instances survived their "
                          f"thread group's exit_group")
            for lane in arguments.lane or LANES:
                for shape in arguments.shape or SHAPES:
                    case = Case(work, lane, shape, dispatch)
                    profile = case.run()
                    outcome, detail = classify(case, profile, None)
                    if outcome != "survived" or not profile["released"]:
                        failures.append(f"{case.name} profile: {outcome} {detail}")
                        print(f"FAIL {case.name} profile run: {outcome} {detail}\n{profile['output']}")
                        continue
                    requests = profile["requests"]
                    points = hold_points(requests, arguments.every)
                    if not points:
                        # Every lane's call is mediated, so no request means the
                        # profile no longer sees Ginux's requests: fail, not pass.
                        failures.append(f"{case.name} profile: no request on the caller")
                        print(f"FAIL {case.name}: Ginux made no request on the caller")
                        continue
                    for hold in points:
                        total += 1
                        result = case.run(hold)
                        if result["killed"] is None:
                            outcome, detail = "unreached", f"request {hold} was not made"
                        else:
                            outcome, detail = classify(case, result, hold)
                        label = f"{case.name} kill at #{hold} {requests[hold - 1]}"
                        if outcome == "survived":
                            print(f"PASS {label}")
                        elif outcome == "known" and not arguments.strict:
                            known.append(f"{label}: {detail}")
                            print(f"KNOWN {label}: {detail}")
                        else:
                            failures.append(f"{label}: {outcome} {detail}")
                            print(f"FAIL {label}: {outcome} {detail}")
    print(f"kill-at-stop: {total} runs, {len(failures)} failed, {len(known)} known limitations")
    if failures:
        sys.exit(1)


if __name__ == "__main__":
    main()
