#!/usr/bin/env python3
"""Check `ginux native` supervision edges with a fixture as /usr/bin/bash (Linux/root)."""
import os
import array
import fcntl
import resource
import socket
import threading
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


def main():
    if len(sys.argv) != 3 or os.geteuid() != 0:
        sys.exit("usage (as root): test-native-supervision.py <ginux binary> <native fixture>")
    binary, fixture = (str(Path(arg).resolve()) for arg in sys.argv[1:])
    config = Path(__file__).resolve().parent.parent / "config/instance-gate5.toml"
    with tempfile.TemporaryDirectory(prefix="ginux-native-") as directory:
        work = Path(directory)
        # The tracee drops to UID 65534 and must be able to execute the copies.
        shutil.copyfile(binary, work / "ginux")
        (work / "ginux").chmod(0o755)
        root = work / "root"
        (root / "usr/bin").mkdir(parents=True)
        shutil.copyfile(fixture, root / "usr/bin/bash")
        (root / "usr/bin/bash").chmod(0o755)
        (root / "tmp").mkdir()
        (root / "tmp").chmod(0o1777)
        (root / "large").write_bytes(b"r" * (1024 * 1024 + 1))
        work.chmod(0o755)

        configured = work / "configured.toml"
        configured.write_text(config.read_text().replace('init = "/bin/bash"',
            'init = "/usr/bin/bash"') + """
[contract.filesystem]
read = ["/"]
write = ["/"]
create = ["/"]
[contract.kernel]
proc_read = ["/"]
sys_read = ["/"]
""")

        def run(scenario, instance=config, stdin=None, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, configured_launch=False, **options):
            (root / "scenario").write_text(scenario)
            proc = subprocess.run([str(work / "ginux"), "native", str(instance), str(root)]
                                  + (["configured"] if instance == configured or configured_launch else []),
                                  stdin=stdin, stdout=stdout, stderr=stderr, timeout=30, **options)
            # Audit records and fixture output have separate writers. Merge
            # only after capture so a concurrent audit fragment cannot prefix
            # an otherwise complete fixture line.
            output = (proc.stdout or b"") + (proc.stderr or b"")
            return proc.returncode, output.decode(errors="replace")

        def check(name, ok, code, output):
            if not ok:
                raise RuntimeError(f"{name}: exit={code}\n{output}")
            print(f"PASS native {name}")

        # Host directories must not reach the chrooted workload: as a
        # standard stream the instance does not start, and every other
        # inherited descriptor is closed. A closed stream starts as before.
        outside = work / "outside"
        outside.mkdir()
        directory = os.open(outside, os.O_RDONLY | os.O_DIRECTORY)
        try:
            for stream, reason in (("stdin", "input"), ("stdout", "output"), ("stderr", "error")):
                code, out = run("fork", **{stream: directory})
                # With stdout a directory the refusal has nowhere to print.
                check(f"directory {stream} refused", code == 1
                      and "GINUX_FIXTURE" not in out
                      and (stream == "stdout" or f"standard {reason} is a directory" in out),
                      code, out)
            for number in (239, 242, 300):
                os.dup2(directory, number, inheritable=True)
            try:
                code, out = run("descriptors", pass_fds=(239, 242, 300))
            finally:
                for number in (239, 242, 300):
                    os.close(number)
            check("inherited descriptors closed", code == 0
                  and all(f"GINUX_FIXTURE: fd-{number}=-9\n" in out for number in (239, 242, 300))
                  and "GINUX_FIXTURE: fd-240=0\n" in out and "GINUX_FIXTURE: fd-241=0\n" in out,
                  code, out)
        finally:
            os.close(directory)
        path_directory = os.open(outside, os.O_PATH | os.O_DIRECTORY)
        try:
            code, out = run("fork", stdin=path_directory)
            check("O_PATH directory stdin refused", code == 1
                  and "standard input is a directory" in out, code, out)
        finally:
            os.close(path_directory)
        with (work / "regular").open("w+") as stream:
            code, out = run("fork", stdin=stream)
            check("regular stdin starts", code == 0
                  and "GINUX_FIXTURE: fork=-38\n" in out, code, out)
        code, out = run("fork", preexec_fn=lambda: os.close(0))
        check("closed stdin starts", code == 0 and "GINUX_FIXTURE: fork=-38\n" in out, code, out)

        # Without child supervision a host fork would run unsupervised.
        code, out = run("fork")
        check("fork denied", code == 0 and "GINUX_FIXTURE: fork=-38\n" in out
              and "unsupervised child ran" not in out and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        # A link target of 512 bytes or more must not be resolved from its
        # first 512 bytes: the full target reaches the denied directory.
        (root / "denied").mkdir(exist_ok=True)
        (root / "denied").chmod(0o777)
        (root / "denied/file").write_text("keep")
        (root / "denied/file").chmod(0o666)
        denied_write = work / "denied-write.toml"
        denied_write.write_text(configured.read_text().replace(
            'write = ["/"]\n', 'write = ["/"]\ndeny = ["/denied"]\n', 1))
        if denied_write.read_text() == configured.read_text():
            raise RuntimeError("write deny was not added to the configuration")
        code, out = run("3", denied_write, configured_launch=True)
        check("long link target write denied", code == 0
              and "GINUX_FIXTURE: long-link-setup=1\n" in out
              and "GINUX_FIXTURE: long-link-open=-1\n" in out
              and (root / "denied/file").read_text() == "keep", code, out)

        # fcntl cannot make the host kernel signal another process.
        code, out = run("guard")
        check("signal-driven I/O refused", code == 0
              and all(f"GINUX_FIXTURE: {name}=-1\n" in out
                      for name in ("setown", "setown-ex", "setsig", "async"))
              and "GINUX_FIXTURE: nonblock=0\n" in out, code, out)

        # Invalid FDs make the baseline safe: an admitted host ioctl returns
        # EBADF; the argument guard must instead return EPERM before dispatch.
        code, out = run("quiet-ioctl", configured)
        check("native ioctl signal routing refused", code == 0
              and all(f"GINUX_FIXTURE: {name}=-1\n" in out for name in
                      ("fioasync", "fiosetown", "siocspgrp", "high-fioasync"))
              and "GINUX_FIXTURE: tcgets=-9\n" in out, code, out)

        # The thread identity matches the virtual pid: set_tid_address returns
        # it instead of the host tid, and PI futexes, which would store the
        # host tid in the futex word, are denied.
        code, out = run("virtual-tid")
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("thread identity is virtual", code == 0 and fixture == [
            "GINUX_FIXTURE: set_tid_address=4242", "GINUX_FIXTURE: getpid=4242",
            "GINUX_FIXTURE: gettid=-38", "GINUX_FIXTURE: futex_lock_pi=-1",
            "GINUX_FIXTURE: pi_word=0", "GINUX_FIXTURE: futex_lock_pi_flags=-1",
            "GINUX_FIXTURE: pi_flags_word=0"] and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        code, out = run("virtual-tid", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("configured thread identity is virtual", code == 0 and fixture == [
            "GINUX_FIXTURE: set_tid_address=1", "GINUX_FIXTURE: getpid=1",
            "GINUX_FIXTURE: gettid=1", "GINUX_FIXTURE: futex_lock_pi=-1",
            "GINUX_FIXTURE: pi_word=0", "GINUX_FIXTURE: futex_lock_pi_flags=-1",
            "GINUX_FIXTURE: pi_flags_word=0"] and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        # Threads are joined over a futex and never reaped by wait4, so each
        # finished thread must free its task slot: more threads one after
        # another than the table holds still run, and a child process stays
        # waitable. A task killed while its stop is deferred must not have
        # that stop replayed on its dead pid.
        code, out = run("^-thread-exit", configured)
        check("finished threads free their slots", code == 0
              and "GINUX_FIXTURE: thread-exits=200\n" in out
              and "GINUX_FIXTURE: thread-exit-child-status=7\n" in out
              and "GINUX_FIXTURE: deferred-victim-signal=9\n" in out
              and "GINUX_FIXTURE: deferred-holder-status=0\n" in out
              and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        # A thread other than its group's leader may exec, in a child process
        # and in the instance's first process. Linux kills the other threads,
        # blocked in a futex or held in a deferred mkdir, and the new program
        # goes on under the leader's virtual pid. It keeps its parent and the
        # calling thread's descriptors, and no descriptor barrier or
        # filesystem lease stays behind to block its open and mkdir.
        code, out = run(">-thread-exec", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("a thread's exec continues as its process", code == 0 and fixture == [
            "GINUX_FIXTURE: thread-exec-idle=1",
            "GINUX_FIXTURE: thread-exec-pid=2", "GINUX_FIXTURE: thread-exec-tid=2",
            "GINUX_FIXTURE: thread-exec-ppid=1", "GINUX_FIXTURE: thread-exec-virtual-read=8",
            "GINUX_FIXTURE: thread-exec-leader-virtual-read=8",
            "GINUX_FIXTURE: thread-exec-fd-link=0",
            "GINUX_FIXTURE: thread-exec-open=1", "GINUX_FIXTURE: thread-exec-mkdir=0",
            "GINUX_FIXTURE: thread-exec-child-status=7",
            "GINUX_FIXTURE: thread-exec-deferred-status=9",
            "GINUX_FIXTURE: thread-exec-holder-status=0",
            "GINUX_FIXTURE: thread-exec-pid=1", "GINUX_FIXTURE: thread-exec-tid=1",
            "GINUX_FIXTURE: thread-exec-ppid=0", "GINUX_FIXTURE: thread-exec-virtual-read=8",
            "GINUX_FIXTURE: thread-exec-leader-virtual-read=8",
            "GINUX_FIXTURE: thread-exec-fd-link=0",
            "GINUX_FIXTURE: thread-exec-open=1", "GINUX_FIXTURE: thread-exec-mkdir=0"]
              and (root / "tmp/thread-exec-child").is_dir()
              and (root / "tmp/thread-exec-init").is_dir()
              and not (root / "tmp/thread-exec-deferred").exists()
              and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        # Virtual kernel descriptors belong to the descriptor table. A
        # thread that unshares it with close_range keeps a copy of them, and
        # its closes reach only its own table, also for a host cgroup.procs
        # descriptor (a path too long for the virtual tree).
        long_cgroup = root / "sys/fs/cgroup/long"
        long_cgroup.mkdir(parents=True, exist_ok=True)
        (long_cgroup / "cgroup.procs").write_text("")
        code, out = run("(-table-virtual", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("virtual descriptors follow their descriptor table", code == 0 and fixture == [
            "GINUX_FIXTURE: table-virtual-open=10000",
            "GINUX_FIXTURE: table-fd-link-access=0", "GINUX_FIXTURE: table-fd-link-open=1",
            "GINUX_FIXTURE: table-unshare-close=0", "GINUX_FIXTURE: table-unshare-copy-read=8",
            "GINUX_FIXTURE: table-cgroup-open-ok=1", "GINUX_FIXTURE: table-unshare-close=0",
            "GINUX_FIXTURE: table-leader-read=8", "GINUX_FIXTURE: table-leader-cgroup-write=2"]
              and (long_cgroup / "cgroup.procs").read_bytes() == b""
              and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        # Exec closes a close-on-exec cgroup.procs descriptor, and a plain
        # file that takes its number is written for real.
        probe = root / "tmp/cloexec-probe"
        code, out = run(")-cgroup-cloexec", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        numbers = [line.rsplit("=", 1)[1] for line in fixture[:2]]
        check("exec closes a close-on-exec cgroup.procs descriptor", code == 0
              and len(fixture) == 3 and fixture[0].startswith("GINUX_FIXTURE: cloexec-cgroup-fd=")
              and fixture[1].startswith("GINUX_FIXTURE: cloexec-probe-fd=")
              and numbers[0] == numbers[1] and int(numbers[0]) >= 0
              and fixture[2] == "GINUX_FIXTURE: cloexec-probe-write=3"
              and probe.read_bytes() == b"abc"
              and "GINUX_NATIVE_CHECK: PASS" in out, code, out)
        # The cgroup containment check below lists this tree.
        shutil.rmtree(root / "sys")

        code, out = run("ysinfo")
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("sysinfo is deterministic and private", code == 0 and fixture == [
            "GINUX_FIXTURE: sysinfo=0", "GINUX_FIXTURE: sysinfo-private=1",
            "GINUX_FIXTURE: totalram=268435456",
            "GINUX_FIXTURE: mem-unit=1", "GINUX_FIXTURE: sysinfo-null=-14"]
            and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        code, out = run("oversized")
        check("oversized I/O uses short transfers",
              code == 0 and "GINUX_FIXTURE: read=1048576\n" in out
              and "GINUX_FIXTURE: pread=1048576\n" in out
              and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        code, out = run("random")
        check("getrandom is a bounded short read",
              code == 0 and "GINUX_FIXTURE: getrandom=256\n" in out
              and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        # A plain SIGTRAP stop is not a syscall stop; supervision must fail
        # closed instead of treating the next syscall entry as an exit.
        code, out = run("trap")
        check("signal stop fails closed", code == 1 and "GINUX_FIXTURE: uname-before=-38\n" in out
              and "uname-after" not in out
              and "GINUX_INSTANCE: failed reason=unexpected native trace stop" in out, code, out)
        # The same failure in a thread while the leader spins. The killed
        # thread stays a zombie until Ginux reaps it, and the leader is not
        # reported before then: a reap of the leader alone never returns, and
        # the run hits the 30 second timeout. Where the thread's lifetime pin
        # fails, the instance fails at the thread's creation instead, also
        # with the thread alive, so any failure reason is accepted.
        code, out = run("Thread-trap", configured)
        check("failure with a live thread exits", code == 1
              and "GINUX_FIXTURE: thread=" not in out
              and "GINUX_INSTANCE: failed reason=" in out, code, out)
        # int 0x80 selects the i386 table; supervision must stop instead of
        # classifying i386 fork (2) as x86-64 open. Without IA32 emulation the
        # host raises SIGSEGV on int 0x80, which ends supervision as an
        # unexpected stop instead.
        code, out = run("int80")
        check("i386 syscall ABI fails closed", code == 1 and "unsupervised child ran" not in out
              and "int80-fork" not in out
              and ("GINUX_INSTANCE: failed reason=native requires the x86-64 syscall ABI" in out
                   or "GINUX_INSTANCE: failed reason=unexpected native trace stop" in out),
              code, out)
        for scenario in ("sigchld-busy", "sigchld"):
            code, out = run(scenario, configured)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            expected = ["GINUX_FIXTURE: sigaction=0", "GINUX_FIXTURE: fork-ok=1"]
            if scenario == "sigchld-busy":
                expected.append("GINUX_FIXTURE: sigchld-userspace=1")
            expected += ["GINUX_FIXTURE: sigchld-poll=1", "GINUX_FIXTURE: sigchld-handled=1",
                         "GINUX_FIXTURE: wait-ok=1", "GINUX_FIXTURE: child-status=7"]
            check(f"SIGCHLD reaches a handler ({scenario})",
                  code == 0 and fixture == expected, code, out)
        # systemd 258+ waits for children through waitid(P_PIDFD), with no
        # fallback.
        code, out = run("pidfd-wait", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("waitid(P_PIDFD) reaps a managed child", code == 0 and fixture == [
            "GINUX_FIXTURE: pidfd-open-ok=1", "GINUX_FIXTURE: waitid-self=-10",
            "GINUX_FIXTURE: waitid-not-pidfd=-9", "GINUX_FIXTURE: waitid-invalid=-9",
            "GINUX_FIXTURE: waitid-high=0", "GINUX_FIXTURE: waitid=0",
            "GINUX_FIXTURE: waited-child=1", "GINUX_FIXTURE: child-status=7"], code, out)
        # Early denials must finish their audit record: an unfinished record
        # keeps the audit lock, and the next audited syscall deadlocks (the
        # run then hits the 30 second timeout).
        code, out = run("bad-selectors", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("early denials finish their audit records", code == 0 and fixture == [
            "GINUX_FIXTURE: pidfd-open-unknown=-3", "GINUX_FIXTURE: waitid-unknown-pid=-1",
            "GINUX_FIXTURE: waitid-bad-type=-1", "GINUX_FIXTURE: getpid-after=1"]
              and out.count("deny result=-3 reason=unknown-process\n") == 1
              and out.count("deny result=-1 reason=unknown-process\n") == 1
              and out.count("deny result=-1 reason=unsupported-wait-id-type\n") == 1,
              code, out)
        # glibc 2.41+ posix_spawn starts children with clone3 CLONE_INTO_CGROUP.
        (root / "sys/fs/cgroup").mkdir(parents=True, exist_ok=True)
        code, out = run("cgroup-clone3", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("clone3 CLONE_INTO_CGROUP starts a child", code == 0 and fixture == [
            "GINUX_FIXTURE: clone3-invalid=-9", "GINUX_FIXTURE: clone3-ordinary=-9",
            "GINUX_FIXTURE: cgroup-open-ok=1", "GINUX_FIXTURE: clone3-ok=1",
            "GINUX_FIXTURE: wait-ok=1", "GINUX_FIXTURE: child-status=7"], code, out)
        code, out = run("Clone-policy", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("unsafe clone flags are denied before host effect", code == 0 and fixture == [
            "GINUX_FIXTURE: clone-untraced=-38",
            "GINUX_FIXTURE: clone3-untraced=-38"], code, out)
        # musl passes the legacy CLONE_DETACHED bit with every thread; the
        # kernel ignores it in clone and refuses it in clone3.
        code, out = run(":-detached-thread", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("legacy CLONE_DETACHED thread starts", code == 0 and fixture == [
            "GINUX_FIXTURE: detached-thread=1",
            "GINUX_FIXTURE: detached-clone3=-22",
            "GINUX_FIXTURE: clone3-after-refusal=1"], code, out)
        # A child belongs to the process: a thread that is not the group
        # leader waits for the leader's child, and the leader for the thread's.
        code, out = run("<-thread-wait", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("any thread of a process waits for its children", code == 0 and fixture == [
            "GINUX_FIXTURE: thread-waits-main-child=1",
            "GINUX_FIXTURE: main-waits-thread-child=1",
            "GINUX_FIXTURE: thread-waits-non-child=-10",
            "GINUX_FIXTURE: thread-gets-sigchld=1"], code, out)
        code, out = run("arguments", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("immutable clone3 arguments and cleanup", code == 0
              and out.count("GINUX_POLICY_AUDIT: action=deny policy=clone-arguments result=-1") == 5
              and fixture == [
            "GINUX_FIXTURE: readonly-clone=1", "GINUX_FIXTURE: readonly-unchanged=1",
            "GINUX_FIXTURE: clone-zero-tail=1", "GINUX_FIXTURE: clone-pidfd=1", "GINUX_FIXTURE: pidfd-input=1",
            "GINUX_FIXTURE: clone-vfork=1", "GINUX_FIXTURE: vfork-unchanged=1",
            "GINUX_FIXTURE: clone-short=-22", "GINUX_FIXTURE: clone-large=-7",
            "GINUX_FIXTURE: clone-unreadable=-14", "GINUX_FIXTURE: clone-short-cgroup=-22",
            "GINUX_FIXTURE: clone-kernel-error=-38", "GINUX_FIXTURE: error-unchanged=1",
            "GINUX_FIXTURE: clone-tail=-7", "GINUX_FIXTURE: clone-version0=1",
            "GINUX_FIXTURE: snapshot-mmap=-1", "GINUX_FIXTURE: snapshot-mprotect=-1",
            "GINUX_FIXTURE: snapshot-munmap=-1", "GINUX_FIXTURE: snapshot-madvise=-1",
            "GINUX_FIXTURE: snapshot-mremap=-1", "GINUX_FIXTURE: snapshot-repeated=160"], code, out)
        # fchmod on descriptors 0-2 is judged by the file behind them, the
        # same as on any other descriptor.
        denied_config = work / "denied.toml"
        denied_config.write_text(configured.read_text().replace(
            'create = ["/"]\n', 'create = ["/"]\ndeny = ["/denied"]\n', 1))
        for name, mode in (("denied/secret", 0o600), ("open/file", 0o640)):
            (root / name).parent.mkdir(exist_ok=True)
            (root / name).write_text("data")
            (root / name).chmod(mode)
            os.chown(root / name, 65534, 65534)
        code, out = run("6-low-fd-fchmod", denied_config, configured_launch=True)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("fchmod on a low descriptor honours the write deny list", code == 0 and fixture == [
            "GINUX_FIXTURE: low-fd-denied-open=1", "GINUX_FIXTURE: low-fd-denied-fchmod=1",
            "GINUX_FIXTURE: low-fd-allowed-open=1", "GINUX_FIXTURE: low-fd-allowed-fchmod=1"]
              and (root / "denied/secret").stat().st_mode & 0o777 == 0o600
              and (root / "open/file").stat().st_mode & 0o777 == 0o600, code, out)
        # PIDFD_GET_INFO must not reach the host: it reports host pids.
        code, out = run("host-info", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("PIDFD_GET_INFO is ENOTTY", code == 0 and fixture == [
            "GINUX_FIXTURE: pidfd-open-ok=1", "GINUX_FIXTURE: pidfd-info=-25",
            "GINUX_FIXTURE: pidfd-info-high=-25", "GINUX_FIXTURE: pidfd-info-invalid=-25",
            "GINUX_FIXTURE: unrelated-ioctl=-9", "GINUX_FIXTURE: wait-ok=1"], code, out)
        # systemd reaps with waitid; each reaped child must free its slot.
        code, out = run("many-reap", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("waitid releases reaped children", code == 0 and fixture == [
            "GINUX_FIXTURE: waitid-peek=0", "GINUX_FIXTURE: waitid-after-peek=0",
            "GINUX_FIXTURE: waitid-reaped=200"], code, out)
        code, out = run("null-wait", configured,
                        preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_NOFILE, (512, 512)))
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("null-siginfo waitid and private pin reuse", code == 0 and fixture == [
            "GINUX_FIXTURE: null-nohang=0", "GINUX_FIXTURE: null-peek=0",
            "GINUX_FIXTURE: null-selector-preserved=1",
            "GINUX_FIXTURE: null-after-peek=0", "GINUX_FIXTURE: null-rewait=-10",
            "GINUX_FIXTURE: null-invalid-options=-22", "GINUX_FIXTURE: null-rusage-fault=-14",
            "GINUX_FIXTURE: fault-rewait=-10", "GINUX_FIXTURE: null-reaped=800"], code, out)
        # A translated pid selector goes back to the guest's virtual pid, also
        # when an SA_RESTART handler makes the kernel reissue the wait.
        code, out = run("juggled-pids", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("translated pid selectors are restored", code == 0 and fixture == [
            "GINUX_FIXTURE: kill-self=0", "GINUX_FIXTURE: kill-selector-preserved=1",
            "GINUX_FIXTURE: pidfd-open-ok=1", "GINUX_FIXTURE: pidfd-selector-preserved=1",
            "GINUX_FIXTURE: restarted-wait=1", "GINUX_FIXTURE: child-status=7",
            "GINUX_FIXTURE: signal-handled=1", "GINUX_FIXTURE: helper-wait=1"], code, out)
        # A child's exit interrupts each timed call (under ptrace its SIGCHLD,
        # ignored by default, stops the task). poll, relative clock_nanosleep
        # and a timed futex wait return ERESTART_RESTARTBLOCK and continue as
        # restart_syscall, admitted as the continuation of the call under the
        # operation that admitted it. Each runs to its timeout, a poll
        # interrupted twice too. With a SIGCHLD handler the poll returns
        # EINTR; restart_syscall on its own, also right after the handler
        # ran, stays unknown to the contract (ENOSYS).
        code, out = run("%-restart", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        operations = {"7": "syscall.poll", "230": "syscall.clock_nanosleep",
                      "202": "syscall.futex"}
        continuations = [(line.split(" restart-of=", 1)[1].split()[0],
                          line.split(" operation=", 1)[1].split()[0])
                         for line in out.splitlines()
                         if "surface=restart-continuation" in line]
        check("interrupted timed calls continue through restart_syscall", code == 0
              and fixture == ["GINUX_FIXTURE: restart-bare=-38",
                              "GINUX_FIXTURE: restart-poll=0",
                              "GINUX_FIXTURE: restart-clock-nanosleep=0",
                              "GINUX_FIXTURE: restart-futex=-110",
                              "GINUX_FIXTURE: restart-poll-twice=0",
                              "GINUX_FIXTURE: restart-handler-installed=0",
                              "GINUX_FIXTURE: restart-handled-poll=-4",
                              "GINUX_FIXTURE: restart-handled-bare=-38",
                              "GINUX_FIXTURE: restart-handler-ran=1"]
              and set(operations) <= {number for number, _ in continuations}
              # One poll interrupted once and one twice: at least three.
              and sum(number == "7" for number, _ in continuations) >= 3
              and all(operations.get(number) == operation
                      for number, operation in continuations), code, out)
        credential_config = work / "credential.toml"
        credential_config.write_text(configured.read_text().replace(
            '[network]\nbackend = "none"', '[network]\nbackend = "shared"'))
        network_config = work / "network.toml"
        network_config.write_text(configured.read_text().replace(
            '[network]\nbackend = "none"', '''[contract.network]
default = "deny"
inbound = ["udp:18081"]
outbound = ["udp:18081"]

[network]
backend = "shared"'''))
        code, out = run("Network-sends", network_config, configured_launch=True)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("shared-network sends use bounded immutable destinations", code == 0 and fixture == [
            "GINUX_FIXTURE: sendto-allowed=1", "GINUX_FIXTURE: sendto-denied=-1",
            "GINUX_FIXTURE: sendmsg-allowed=1", "GINUX_FIXTURE: sendmsg-denied=-1",
            "GINUX_FIXTURE: sendmmsg-allowed=2", "GINUX_FIXTURE: sendmmsg-lengths=1",
            "GINUX_FIXTURE: sendmmsg-denied=-1", "GINUX_FIXTURE: sendto-family=-22",
            "GINUX_FIXTURE: sendmsg-oversized=-7", "GINUX_FIXTURE: sendmsg-many-iov=-7",
            "GINUX_FIXTURE: sendmmsg-many=-22", "GINUX_FIXTURE: connect=0",
            "GINUX_FIXTURE: connected-sendto=1", "GINUX_FIXTURE: connected-sendmsg=1"],
            code, out)
        # A write open of /proc/self/fd/N writes the file N names, and a link
        # of it names that file again, so the write-deny list covers both,
        # also through an O_PATH descriptor of a symlink; reading and
        # read-only reopens still work.
        locked = root / "locked"
        locked.mkdir()
        (locked / "file").write_bytes(b"original")
        (locked / "file").chmod(0o666)
        reopen_config = work / "proc-fd-reopen.toml"
        reopen_config.write_text(configured.read_text().replace(
            'create = ["/"]\n', 'create = ["/"]\ndeny = ["/locked"]\n', 1))
        if 'deny = ["/locked"]' not in reopen_config.read_text():
            raise RuntimeError("write-deny list was not added to the configuration")
        code, out = run("4-proc-fd-reopen", reopen_config, configured_launch=True)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        content = (locked / "file").read_bytes()
        created = [name for name in ("locked-alias", "locked-alias-follow")
                   if (root / "tmp" / name).exists()]
        allowed, allowed_alias = root / "tmp/allowed-file", root / "tmp/allowed-alias"
        allowed_linked = (allowed.exists() and allowed_alias.exists()
                          and os.path.samefile(allowed, allowed_alias)
                          and allowed_alias.read_bytes() == b"allowed")
        shutil.rmtree(locked)
        for name in ("locked-link", "locked-alias", "locked-alias-follow", "allowed-file",
                     "allowed-alias"):
            (root / "tmp" / name).unlink(missing_ok=True)
        check("proc fd write reopen and link honour the write-deny list", code == 0 and fixture == [
            "GINUX_FIXTURE: locked-read-open=1", "GINUX_FIXTURE: locked-symlink=0",
            "GINUX_FIXTURE: locked-link-path-open=1", "GINUX_FIXTURE: allowed-create=1",
            "GINUX_FIXTURE: allowed-write=7", "GINUX_FIXTURE: allowed-directory=1",
            "GINUX_FIXTURE: locked-write-open=-1", "GINUX_FIXTURE: locked-write-openat=-1",
            "GINUX_FIXTURE: locked-link-write-openat=-1",
            "GINUX_FIXTURE: locked-link-nofollow-openat=-40",
            "GINUX_FIXTURE: locked-hardlink=-1", "GINUX_FIXTURE: locked-hardlink-follow=-1",
            "GINUX_FIXTURE: locked-alias-write-open=-2", "GINUX_FIXTURE: allowed-hardlink=0",
            "GINUX_FIXTURE: locked-read-reopen=1", "GINUX_FIXTURE: locked-read=8",
            "GINUX_FIXTURE: locked-read-reopen-open=1", "GINUX_FIXTURE: locked-read-content=1"]
              and content == b"original" and not created and allowed_linked, code,
              f"{out}locked file: {content!r} created links: {created} "
              f"allowed alias linked: {allowed_linked}")
        # The supervisor makes systemd's propagation link itself. Neither
        # `..` nor a symlink the workload plants on /run/systemd/propagate or
        # below it may send that link to a host directory outside the
        # instance root, and a descriptor of a host file (stdin here) may
        # not get a name inside the instance.
        propagate_outside = work / "propagate-outside"
        propagate_outside.mkdir()
        propagate_outside.chmod(0o1777)
        propagate_host = work / "propagate-host"
        propagate_host.write_bytes(b"host")
        propagate_host.chmod(0o666)
        (root / "run/systemd").mkdir(parents=True)
        for directory in (root / "run", root / "run/systemd"):
            directory.chmod(0o777)
        (root / "propagate-outside").write_text(str(propagate_outside))
        with propagate_host.open("rb") as stream:
            code, out = run("+-propagate-link", configured, stdin=stream)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        escaped = sorted(path.name for path in propagate_outside.iterdir())
        propagate_file = root / "tmp/propagate-file"
        propagated_directory = root / "run/systemd/propagated"
        staged = propagated_directory / ".os-release-stage/os-release"
        tmpfile = propagated_directory / ".os-release-stage/tmpfile"
        long_staged = propagated_directory / ("d" * 200) / ("l" * 200)
        propagated = (propagate_file.exists() and staged.exists() and long_staged.exists()
                      and os.path.samefile(propagate_file, staged)
                      and os.path.samefile(propagate_file, long_staged)
                      and staged.read_bytes() == b"propagated"
                      and tmpfile.exists() and tmpfile.read_bytes() == b"tmpfile")
        refused = [name for name in ("dot", "host") if (propagated_directory / name).exists()]
        host_links = propagate_host.stat().st_nlink
        shutil.rmtree(root / "run")
        propagate_file.unlink(missing_ok=True)
        (root / "propagate-outside").unlink()
        check("propagation link stays inside the instance root", code == 0 and fixture == [
            "GINUX_FIXTURE: propagate-create=1", "GINUX_FIXTURE: propagate-write=10",
            "GINUX_FIXTURE: propagate-mkdir=0", "GINUX_FIXTURE: propagate-stage-mkdir=0",
            "GINUX_FIXTURE: propagate-tmpfile=1", "GINUX_FIXTURE: propagate-tmpfile-write=7",
            "GINUX_FIXTURE: propagate-link=0", "GINUX_FIXTURE: propagate-tmpfile-link=0",
            "GINUX_FIXTURE: propagate-long-mkdir=0", "GINUX_FIXTURE: propagate-long-link=0",
            "GINUX_FIXTURE: propagate-dotdot-link=-1", "GINUX_FIXTURE: propagate-dot-link=-1",
            "GINUX_FIXTURE: propagate-host-link=-18",
            "GINUX_FIXTURE: propagate-inner-symlink=0",
            "GINUX_FIXTURE: propagate-inner-link=-40", "GINUX_FIXTURE: propagate-rename=0",
            "GINUX_FIXTURE: propagate-symlink=0", "GINUX_FIXTURE: propagate-escape-link=-40"]
              and not escaped and propagated and not refused and host_links == 1, code,
              f"{out}outside directory: {escaped} propagated: {propagated} "
              f"created: {refused} host file links: {host_links}")
        alias_config = work / "network-alias.toml"
        alias_config.write_text(network_config.read_text().replace(
            'backend = "shared"', '''backend = "shared"
interface = "lo"
source = "127.0.0.1"
port_forwards = ["udp/lo/18083/18081"]'''))
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as denied_receiver:
            denied_receiver.bind(("127.0.0.1", 18082))
            denied_receiver.settimeout(0.1)
            code, out = run("Alias-sockets", alias_config, configured_launch=True)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            try:
                denied_packet = denied_receiver.recv(1)
            except TimeoutError:
                denied_packet = b""
        check("socket aliases retain network authority", code == 0 and fixture == [
            "GINUX_FIXTURE: socket-alias-created=1",
            "GINUX_FIXTURE: socket-dup-denied=-1",
            "GINUX_FIXTURE: socket-dup2-denied=-1",
            "GINUX_FIXTURE: socket-dup3-denied=-1",
            "GINUX_FIXTURE: socket-fcntl-denied=-1",
            "GINUX_FIXTURE: socket-fcntl-cloexec-denied=-1",
            "GINUX_FIXTURE: socket-alias-allowed=1",
            "GINUX_FIXTURE: socket-connect=0",
            "GINUX_FIXTURE: socket-connect-alias=0",
            "GINUX_FIXTURE: socket-connected-alias=1",
            "GINUX_FIXTURE: socket-translated-bind=1",
            "GINUX_FIXTURE: socket-translated-alias=1",
            "GINUX_FIXTURE: netlink-alias-fail-closed=1",
            "GINUX_FIXTURE: socket-dup3-invalid=-22",
            "GINUX_FIXTURE: socket-after-failed-dup=-1",
            "GINUX_FIXTURE: socket-dup2-invalid=-9",
            "GINUX_FIXTURE: socket-after-failed-replace=-1",
            "GINUX_FIXTURE: socket-close-range-invalid=-22",
            "GINUX_FIXTURE: socket-after-failed-close-range=-1",
            "GINUX_FIXTURE: socket-close-invalid=-9",
            "GINUX_FIXTURE: socket-after-failed-close=-1",
            "GINUX_FIXTURE: socket-private-fork=1",
            "GINUX_FIXTURE: socket-shared-close=1",
            "GINUX_FIXTURE: socket-replaced=1",
            "GINUX_FIXTURE: socket-closed=1",
            "GINUX_FIXTURE: socket-close-range=1",
            "GINUX_FIXTURE: socket-survivor-denied=-1",
            "GINUX_FIXTURE: scm-rights-denied=-1",
            "GINUX_FIXTURE: scm-rights-multiple-denied=-1",
            "GINUX_FIXTURE: scm-rights-not-received=1",
            "GINUX_FIXTURE: socket-alias-capacity=1",
            "GINUX_FIXTURE: socket-after-capacity=-1",
            "GINUX_FIXTURE: socket-exec-dropped=1",
            "GINUX_FIXTURE: socket-exec-kept=1",
            "GINUX_FIXTURE: socket-exec-policy=-1"] and denied_packet == b"",
            code, out)

        # SCM_RIGHTS from a trusted host peer must not leave an unclassified
        # descriptor in the instance. Exercise both receive APIs and multiple
        # descriptors in one control message.
        rights_path = root / "tmp/inbound-rights.sock"
        rights_errors = []
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as rights_server:
            rights_server.bind(str(rights_path))
            rights_path.chmod(0o777)
            rights_server.listen(1)
            rights_server.settimeout(10)
            first = os.open(work / "regular", os.O_RDONLY)
            second = os.open("/dev/null", os.O_RDONLY)

            def send_rights():
                try:
                    connection, _ = rights_server.accept()
                    with connection:
                        connection.settimeout(10)
                        if connection.recv(1) != b"1":
                            raise RuntimeError("recvmsg rights handshake failed")
                        connection.sendmsg(
                            [b"x"],
                            [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                              array.array("i", [first, second]))])
                        if connection.recv(1) != b"2":
                            raise RuntimeError("recvmmsg rights handshake failed")
                        connection.sendmsg(
                            [b"y"],
                            [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                              array.array("i", [first]))])
                except BaseException as error:
                    rights_errors.append(error)

            rights_thread = threading.Thread(target=send_rights)
            rights_thread.start()
            try:
                code, out = run("Inbound-rights", credential_config,
                                configured_launch=True)
            finally:
                rights_thread.join(timeout=12)
                os.close(first)
                os.close(second)
        if rights_thread.is_alive():
            raise RuntimeError(f"inbound SCM_RIGHTS sender did not finish: exit={code}\n{out}")
        if rights_errors:
            raise RuntimeError(
                f"inbound SCM_RIGHTS sender failed: {rights_errors[0]} exit={code}\n{out}")
        fixture = [line for line in out.splitlines()
                   if line.startswith("GINUX_FIXTURE: ")]
        check("inbound SCM_RIGHTS descriptors are reclaimed", code == 0 and fixture == [
            "GINUX_FIXTURE: inbound-rights-recvmsg=-1",
            "GINUX_FIXTURE: inbound-rights-recvmsg-closed=1",
            "GINUX_FIXTURE: inbound-rights-recvmmsg=-1",
            "GINUX_FIXTURE: inbound-rights-recvmmsg-closed=1"], code, out)
        code, out = run("W-socket-families", credential_config, configured_launch=True)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("unsupported socket families fail before host effect", code == 0 and fixture == [
            "GINUX_FIXTURE: abstract-unix-send=-1",
            "GINUX_FIXTURE: netlink-socket=-97"], code, out)
        code, out = run("expired-credentials", credential_config, configured_launch=True)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("queued credentials survive sender reap", code == 0 and fixture == [
            "GINUX_FIXTURE: credential-wait=0", "GINUX_FIXTURE: credential-recv=1",
            "GINUX_FIXTURE: credential-pid=1", "GINUX_FIXTURE: credential-uid=1",
            "GINUX_FIXTURE: credential-gid=1"], code, out)
        # A denied file's timestamps and extended attributes stay as they
        # were through a descriptor (futimens, AT_EMPTY_PATH, fsetxattr,
        # fremovexattr), a path, a directory descriptor and a followed
        # symlink; the same calls on an allowed file, and utimensat on the
        # symlink itself, still work. AT_EMPTY_PATH (also with AT_FDCWD) is judged
        # by the file or directory it acts on; a pipe is refused.
        metadata_config = work / "metadata-deny.toml"
        metadata_config.write_text(configured.read_text().replace(
            'create = ["/"]\n', 'create = ["/"]\ndeny = ["/deny"]\n', 1))
        (root / "deny").mkdir()
        denied_file, allowed_file = root / "deny/file", root / "allowed"
        for path in (denied_file, allowed_file):
            path.write_bytes(b"m")
            os.chown(path, 65534, 65534)
            os.utime(path, (1500000000, 1500000000))
        (root / "allowdir").mkdir()
        os.chown(root / "allowdir", 65534, 65534)
        os.utime(root / "allowdir", (1500000000, 1500000000))
        os.utime(root / "deny", (1500000000, 1500000000))
        os.chown(root / "deny", 65534, 65534)
        for path in (denied_file, allowed_file):
            path.chmod(0o644)
        (root / "via-link").symlink_to("/deny/file")
        os.lchown(root / "via-link", 65534, 65534)
        try:
            os.setxattr(denied_file, "user.ginux", b"keep")
            xattrs_kept = lambda: os.getxattr(denied_file, "user.ginux") == b"keep"
        except OSError:
            # No user xattrs on this filesystem: Ginux must still answer
            # EPERM, which the fixture lines below prove.
            xattrs_kept = lambda: True
        # Standard input for the memfd checks: an unlinked file called
        # "memfd:x" inside the denied directory.
        named_memfd = root / "deny/memfd:x"
        named_memfd.write_bytes(b"keep")
        with open(named_memfd, "r+b", buffering=0) as stdin_file:
            named_memfd.unlink()
            os.utime(root / "deny", (1500000000, 1500000000))
            code, out = run("5-metadata-deny", metadata_config, stdin=stdin_file,
                            configured_launch=True)
            named_memfd_size = os.fstat(stdin_file.fileno()).st_size
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("write-deny covers utimensat, fsetxattr and fremovexattr", code == 0 and fixture == [
            "GINUX_FIXTURE: metadata-futimens-denied=-1",
            "GINUX_FIXTURE: metadata-utimensat-denied=-1",
            "GINUX_FIXTURE: metadata-utimensat-relative-denied=-1",
            "GINUX_FIXTURE: metadata-utimensat-symlink-followed-denied=-1",
            "GINUX_FIXTURE: metadata-utimensat-empty-denied=-1",
            "GINUX_FIXTURE: metadata-fsetxattr-denied=-1",
            "GINUX_FIXTURE: metadata-fremovexattr-denied=-1",
            "GINUX_FIXTURE: metadata-ftruncate-denied=-1",
            "GINUX_FIXTURE: metadata-fallocate-denied=-1",
            "GINUX_FIXTURE: metadata-utimensat-allowed=0",
            "GINUX_FIXTURE: metadata-futimens-allowed=0",
            "GINUX_FIXTURE: metadata-ftruncate-allowed=0",
            "GINUX_FIXTURE: metadata-fallocate-allowed=0",
            "GINUX_FIXTURE: metadata-ftruncate-readonly-allowed=-22",
            "GINUX_FIXTURE: metadata-fallocate-readonly-allowed=-9",
            "GINUX_FIXTURE: metadata-utimensat-empty-allowed=0",
            "GINUX_FIXTURE: metadata-utimensat-symlink-itself-allowed=0",
            "GINUX_FIXTURE: metadata-fchmodat2-empty-denied=-1",
            "GINUX_FIXTURE: metadata-fchmodat2-empty-allowed=0",
            "GINUX_FIXTURE: metadata-empty-pipe-denied=-1",
            "GINUX_FIXTURE: metadata-cwd-chdir-allowed=0",
            "GINUX_FIXTURE: metadata-cwd-empty-allowed=0",
            "GINUX_FIXTURE: metadata-cwd-chdir-denied=0",
            "GINUX_FIXTURE: metadata-cwd-empty-denied=-1",
            "GINUX_FIXTURE: metadata-memfd-created=1",
            "GINUX_FIXTURE: metadata-memfd-ftruncate=0",
            "GINUX_FIXTURE: metadata-memfd-ftruncate-size=100",
            "GINUX_FIXTURE: metadata-memfd-fallocate=0",
            "GINUX_FIXTURE: metadata-memfd-fallocate-size=200",
            "GINUX_FIXTURE: metadata-memfd-futimens-denied=-1",
            "GINUX_FIXTURE: metadata-memfd-fsetxattr-denied=-1",
            "GINUX_FIXTURE: metadata-memfd-fchmod-denied=-1",
            "GINUX_FIXTURE: metadata-pipe-ftruncate-denied=-1",
            "GINUX_FIXTURE: metadata-pipe-fchmod-denied=-1",
            "GINUX_FIXTURE: metadata-named-memfd-ftruncate-denied=-1"]
            and named_memfd_size == 4
            and (os.stat(denied_file).st_mode & 0o777) == 0o644
            and (os.stat(allowed_file).st_mode & 0o777) == 0o600
            and os.stat(root / "allowdir").st_mtime == 1000000000
            and os.stat(root / "deny").st_mtime == 1500000000
            and os.stat(denied_file).st_mtime == 1500000000
            and os.stat(denied_file).st_atime == 1500000000 and xattrs_kept()
            and os.stat(allowed_file).st_mtime == 1000000000
            and os.lstat(root / "via-link").st_mtime == 1000000000, code, out)
        # An inherited memfd passed in as stdin can also be sized under a
        # write-deny list.
        inherited_memfd = os.memfd_create("inherited")
        try:
            with os.fdopen(inherited_memfd, "r+b", buffering=0) as stdin_memfd:
                code, out = run("5m-memfd-stdin", metadata_config, stdin=stdin_memfd,
                                configured_launch=True)
                inherited_size = os.fstat(stdin_memfd.fileno()).st_size
        except BaseException:
            try:
                os.close(inherited_memfd)
            except OSError:
                pass
            raise
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("inherited memfd stream can be sized under write-deny", code == 0 and fixture == [
            "GINUX_FIXTURE: inherited-memfd-ftruncate=0",
            "GINUX_FIXTURE: inherited-memfd-fallocate=0"]
            and inherited_size == 234, code, out)
        # Without a filesystem write-deny list, fchmod on a memfd or pipe
        # reaches the kernel instead of returning EPERM.
        code, out = run("5f-fchmod-empty-deny", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("fchmod on memfd and pipe works without write-deny", code == 0 and fixture == [
            "GINUX_FIXTURE: fchmod-empty-deny-memfd=0",
            "GINUX_FIXTURE: fchmod-empty-deny-pipe=0",
            "GINUX_FIXTURE: fchmod-empty-deny-memfd-setid=-1",
            "GINUX_FIXTURE: fchmod-empty-deny-null-fd=-1"], code, out)
        # ftruncate judges a descriptor and runs on it as one step: while a
        # thread keeps replacing descriptor 7 with the denied file's
        # descriptor and an allowed file's, truncating 7 refuses the denied
        # file and keeps its bytes, and both outcomes occur.
        (root / "allowed").write_bytes(b"m")
        denied_file.write_bytes(b"keep")
        with open(denied_file, "r+b", buffering=0) as stdin_file:
            code, out = run(";-resize-race", metadata_config, stdin=stdin_file,
                            configured_launch=True)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("ftruncate on a descriptor swapped by a thread keeps the denied file",
              code == 0 and fixture == ["GINUX_FIXTURE: resize-race-allowed-seen=1",
                                        "GINUX_FIXTURE: resize-race-denied-seen=1",
                                        "GINUX_FIXTURE: resize-race-other=0",
                                        "GINUX_FIXTURE: resize-race-denied-size=4"]
              and denied_file.read_bytes() == b"keep", code, out)
        shutil.rmtree(root / "deny")
        shutil.rmtree(root / "allowdir")
        for name in ("allowed", "via-link"):
            (root / name).unlink()
        denied = work / "denied-waitid.toml"
        denied.write_text(configured.read_text().replace('allow = ["*"]\ndeny = []',
                                                       'allow = ["*"]\ndeny = ["waitid"]'))
        code, out = run("zero-effects", denied)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("denied waitid preserves caller registers", code == 0 and fixture == [
            "GINUX_FIXTURE: denied-waitid=-1", "GINUX_FIXTURE: denied-selector-preserved=1"], code, out)

        # Console descriptor tracking follows the host descriptor table:
        # CLONE_FILES children and threads share it, other children own a
        # copy, and exec drops the close-on-exec descriptors, which an open
        # of /dev/console with O_CLOEXEC must make. With console writes
        # denied, a write on a number the exec freed is a plain write.
        denied_console = work / "denied-console-write.toml"
        denied_console.write_text(configured.read_text().replace(
            'deny = ["device.mmio.direct"', 'deny = ["device.console.write", "device.mmio.direct"'))
        if denied_console.read_text() == configured.read_text():
            raise RuntimeError("console write deny was not added to the configuration")
        with open(work / "console-output", "w+b") as console:
            code, out = run("L-console-tracking", denied_console, stdin=console, configured_launch=True)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            check("console tracking follows shared tables and exec", code == 0
                  and fixture == ["GINUX_FIXTURE: protected-close-console=1",
                                  "GINUX_FIXTURE: console-open-ok=1",
                                  "GINUX_FIXTURE: high-bits-dup-console=1",
                                  "GINUX_FIXTURE: shared-dup-console=1",
                                  "GINUX_FIXTURE: shared-reuse-same-number=1",
                                  "GINUX_FIXTURE: shared-reuse-console=0",
                                  "GINUX_FIXTURE: private-close-console=1",
                                  "GINUX_FIXTURE: thread-dup-console=1",
                                  "GINUX_FIXTURE: write-thread-open=-1",
                                  "GINUX_FIXTURE: overwritten-console=0",
                                  "GINUX_FIXTURE: closed-range-console=0",
                                  "GINUX_FIXTURE: console-cloexec=1",
                                  "GINUX_FIXTURE: open-arguments-kept=1",
                                  "GINUX_FIXTURE: cloexec-range-console=1",
                                  "GINUX_FIXTURE: exec-reused-console=0",
                                  "GINUX_FIXTURE: exec-write-reused=-9",
                                  "GINUX_FIXTURE: exec-dropped-console=0",
                                  "GINUX_FIXTURE: exec-kept-console=4"], code, out)

        # Pipe descriptor tracking follows the host descriptor table too:
        # pipes a CLONE_FILES child closes, pipe ends a dup2 replaces and
        # close-on-exec pipes an exec drops leave it, a pipe end dup2 copies
        # onto itself stays, and a workload that makes many more pipes than
        # it holds open at once keeps running.
        # Each pipe2 and each close of a tracked pipe end is one task-pipe
        # record: 16 shared rounds of three, the replaced pair's pipe2 and
        # the close of its write end after the dup2 onto itself (the
        # replaced read end's close is not one), three close-on-exec pipe2
        # calls, and after the exec four pipe2 calls and eight closes.
        code, out = run("F-pipe-tracking", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("pipe tracking follows shared tables, dup2 and exec", code == 0
              and fixture == ["GINUX_FIXTURE: shared-close-released=16",
                              "GINUX_FIXTURE: dup2-over-pipe=1",
                              "GINUX_FIXTURE: dup2-self-pipe=1",
                              "GINUX_FIXTURE: exec-pipes=8",
                              "GINUX_FIXTURE: exec-reused-close=0"]
              and out.count("surface=task-pipe ") == 16 * 3 + 2 + 3 + 4 + 8, code, out)

        # Force a shared-table mutation to remain in the host kernel while a
        # sibling reaches another descriptor operation. The host process owns
        # the conflicting byte-range lock; without the supervisor barrier the
        # sibling dup completes before that lock is released.
        barrier_output = work / "descriptor-barrier-output"
        with barrier_output.open("w+b") as output:
            fcntl.lockf(output, fcntl.LOCK_EX, 1)
            (root / "scenario").write_text("M-descriptor-barrier")
            proc = subprocess.Popen(
                [str(work / "ginux"), "native", str(denied_console), str(root), "configured"],
                stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.PIPE)
            try:
                deadline = time.monotonic() + 30
                while time.monotonic() < deadline:
                    output.flush()
                    if b"GINUX_FIXTURE: barrier-start=1\n" in os.pread(output.fileno(), 4096, 0):
                        break
                    time.sleep(0.05)
                else:
                    raise RuntimeError("descriptor barrier fixture did not start")
                time.sleep(2)
                fcntl.lockf(output, fcntl.LOCK_UN, 1)
                _, error = proc.communicate(timeout=30)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
                fcntl.lockf(output, fcntl.LOCK_UN, 1)
            output.flush()
            output.seek(0)
            out = output.read().decode(errors="replace") + (error or b"").decode(errors="replace")
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("shared descriptor mutations are serialized", proc.returncode == 0 and fixture == [
            "GINUX_FIXTURE: barrier-threads=1",
            "GINUX_FIXTURE: barrier-start=1",
            "GINUX_FIXTURE: sibling-deferred=1",
            "GINUX_FIXTURE: mutation-result=0",
            "GINUX_FIXTURE: sibling-console=1"], proc.returncode, out)

        # With a write-deny list, paths over 511 bytes are judged like short
        # ones: allowed long creates succeed, whole or relative to a long
        # cwd, and a denied one is refused by the policy and leaves no file.
        long_deny = work / "long-path-deny.toml"
        long_deny.write_text(configured.read_text().replace(
            'create = ["/"]\n', 'create = ["/"]\ndeny = ["/tmp/long-denied"]\n', 1))
        if long_deny.read_text() == configured.read_text():
            raise RuntimeError("write deny was not added to the configuration")
        long_dirs = {}
        for base in ("long-allowed", "long-denied"):
            directory = root / "tmp" / base
            for level in range(7):
                if level:
                    directory = directory / ("n" * 100)
                directory.mkdir()
                os.chown(directory, 65534, 65534)
            long_dirs[base] = directory
        code, out = run("8-long-deny-paths", long_deny, configured_launch=True)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("write deny judges paths over 511 bytes", code == 0 and fixture == [
            "GINUX_FIXTURE: long-mkdir=0",
            "GINUX_FIXTURE: long-allowed-write=1",
            "GINUX_FIXTURE: long-denied-write=-1",
            "GINUX_FIXTURE: long-relative-write=1"]
              and "GINUX_POLICY_PATH: requested=/tmp/long-denied/nnn" in out
              and (long_dirs["long-allowed"] / "made/file").is_file()
              and (long_dirs["long-allowed"] / "made/relative").is_file()
              and not (long_dirs["long-denied"] / "file").exists(), code, out)
        # Every descriptor the supervisor tracks as the console, and the
        # vectored and positional writes on it, belong to device.console.write.
        denied_console = work / "denied-console-write.toml"
        denied_console.write_text(configured.read_text().replace(
            'deny = ["device.mmio.direct"', 'deny = ["device.console.write", "device.mmio.direct"'))
        with open(work / "console-output", "w+b") as console:
            code, out = run("K-console-descriptors", denied_console, stdin=console, configured_launch=True)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            check("denied console write covers duplicates and vectored writes", code == 0
                  and fixture == ["GINUX_FIXTURE: stdin-console=1",
                                  "GINUX_FIXTURE: stdout-console=0",
                                  "GINUX_FIXTURE: stderr-console=0",
                                  "GINUX_FIXTURE: console-open-ok=1",
                                  "GINUX_FIXTURE: stderr-after-dup-console=1",
                                  "GINUX_FIXTURE: write-stderr-console=-1",
                                  "GINUX_FIXTURE: write-duplicate=-1",
                                  "GINUX_FIXTURE: writev-console=-1",
                                  "GINUX_FIXTURE: pwrite-duplicate=-1",
                                  "GINUX_FIXTURE: reused-same-number=1",
                                  "GINUX_FIXTURE: write-reused=-9"]
                  and (work / "console-output").read_bytes() == b"", code, out)
        with open(work / "console-output", "w+b") as console:
            code, out = run("K-console-descriptors", configured, stdin=console)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            check("allowed console write still reaches the console", code == 0
                  and fixture[:8] == ["GINUX_FIXTURE: stdin-console=1",
                                      "GINUX_FIXTURE: stdout-console=0",
                                      "GINUX_FIXTURE: stderr-console=0",
                                      "GINUX_FIXTURE: console-open-ok=1",
                                      "GINUX_FIXTURE: stderr-after-dup-console=1",
                                      "GINUX_FIXTURE: write-stderr-console=2",
                                      "GINUX_FIXTURE: write-duplicate=2",
                                      "GINUX_FIXTURE: writev-console=2"]
                  and (work / "console-output").read_bytes().startswith(b"K\nK\nK\n"), code, out)

        # fstat of a standard stream, and readlink of /proc/self/fd/0-2, are
        # the virtual console's only for a descriptor tracked as the console
        # (the console stdin). stdout is a pipe here, and in a child a pipe dup2'd over stdin is a FIFO and
        # a closed stdout is EBADF, all from the kernel.
        with open(work / "console-output", "w+b") as console:
            code, out = run("7-fstat-std-streams", configured, stdin=console)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            check("standard streams are virtual only for the console", code == 0
                  and fixture == ["GINUX_FIXTURE: console-stdin-virtual=1",
                                  "GINUX_FIXTURE: stdout-pipe-fifo=1",
                                  "GINUX_FIXTURE: readlink-console=1",
                                  "GINUX_FIXTURE: readlink-pipe-not-console=1",
                                  "GINUX_FIXTURE: child-std-streams=7"], code, out)

        # The workload runs as host uid and gid 65534. Through fstat,
        # newfstatat of the descriptor with AT_EMPTY_PATH, stat, lstat (as
        # glibc's newfstatat with AT_SYMLINK_NOFOLLOW), newfstatat and statx
        # (git compares lstat's owner with geteuid) a file of that host
        # identity reads as the virtual identity, [access] uid = 1000 and
        # gid = 1000 or root without it; any other owner reads as 65534, uid
        # and gid separately, so root's /scenario and a file of another user
        # never read as the workload's own. A statx with a NULL buffer does
        # not disturb the next fstat.
        identity_config = work / "identity.toml"
        identity_config.write_text(configured.read_text() + "\n[access]\nuid = 1000\ngid = 1000\n")
        (root / "other-owned").write_text("other\n")
        os.chown(root / "other-owned", 4242, 4243)
        (root / "mixed-uid").write_text("mixed\n")
        os.chown(root / "mixed-uid", 65534, 4243)
        (root / "mixed-gid").write_text("mixed\n")
        os.chown(root / "mixed-gid", 4242, 65534)
        methods = ("fstat", "fstatat-empty", "stat", "lstat", "fstatat", "statx")
        for name, instance, virtual_uid, virtual_gid in (
                ("[access] 1000:1000", identity_config, 1000, 1000),
                ("root without [access]", configured, 0, 0)):
            code, out = run("@", instance, configured_launch=True)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            owners = (("own", virtual_uid, virtual_gid), ("root", 65534, 65534),
                      ("other", 65534, 65534), ("mixed-uid", virtual_uid, 65534),
                      ("mixed-gid", 65534, virtual_gid))
            check(f"stat-family owners follow the virtual identity ({name})", code == 0
                  and fixture == [f"GINUX_FIXTURE: process-geteuid={virtual_uid}:{virtual_gid}"]
                  + [f"GINUX_FIXTURE: {file}-{method}={uid}:{gid}"
                     for file, uid, gid in owners for method in methods]
                  + ["GINUX_FIXTURE: statx-null-buffer=-14",
                     f"GINUX_FIXTURE: own-fstat-after-null-statx={virtual_uid}:{virtual_gid}",
                     "GINUX_FIXTURE: own-mode-after-null-statx=32768"]
                  and (root / "tmp/owner-probe").stat().st_uid == 65534, code, out)
        for name in ("other-owned", "mixed-uid", "mixed-gid"):
            os.unlink(root / name)

        # The protected null (240) and console (241) descriptors survive every
        # call that would close, replace or mark them close-on-exec, with
        # descriptor arguments read as 32 bits; a duplicate onto them fails
        # with EPERM, or EBADF from a closed source. Each step runs in its
        # own child, which then writes through both and checks their flags.
        # A range from them still reaches the workload's descriptors above
        # them and unshares. A range from below that goes past them runs in
        # two parts and closes or marks the workload's descriptors from 239
        # to 242 and up to its last descriptor, not 301; a closed console
        # copy at 250 leaves the console view; the caller keeps its argument
        # registers.
        with open(work / "protected-console", "w+b") as console:
            code, out = run("P-protected-descriptors", configured, stdin=console)
            fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
            steps = [("close-high-console", 0), ("close-high-null", 0), ("dup2-console", -1),
                     ("dup2-high-console", -1), ("dup2-console-self", 241), ("dup3-null", -1),
                     ("dup3-high-console", -1), ("dup2-closed-console", -9),
                     ("dup3-closed-null", -9), ("setfd-console", 0), ("setfd-high-null", 0),
                     ("fioclex-console", 0), ("fioclex-high-null", 0), ("fionclex-console", 0),
                     ("console-range", 0), ("inverted-high-range", -22)]
            # F_GETFD of the workload's descriptors 239, 242, 250, 300 and 301
            # after each range (-9 closed, 1 close-on-exec, 0 untouched), and
            # whether 250, a console copy, is still tracked as the console.
            ranges = [("cloexec-range", (1, 1, 1, 1, 1, 1)),
                      ("high-range", (-9, -9, -9, -9, -9, 0)),
                      ("null-range", (0, -9, -9, -9, 0, 0)),
                      ("null-cloexec-range", (0, 1, 1, 1, 0, 1)),
                      ("unshare-range", (-9, -9, -9, -9, 0, 0)),
                      ("span-range", (-9, -9, -9, -9, 0, 0)),
                      ("span-cloexec-range", (1, 1, 1, 1, 0, 1)),
                      ("span-unshare-range", (-9, -9, -9, -9, 0, 0))]
            probes = ("fd-239", "fd-242", "fd-250", "fd-300", "fd-301", "console-250")
            expected = [line for name, result in steps for line in (
                f"GINUX_FIXTURE: {name}={result}", f"GINUX_FIXTURE: {name}-intact=1")]
            expected += ["GINUX_FIXTURE: fd-239=239", "GINUX_FIXTURE: fd-242=242",
                         "GINUX_FIXTURE: fd-250=250", "GINUX_FIXTURE: console-250=1",
                         "GINUX_FIXTURE: fd-300=300", "GINUX_FIXTURE: fd-301=301"]
            expected += [line for name, values in ranges for line in (
                f"GINUX_FIXTURE: {name}=0",
                *(f"GINUX_FIXTURE: {name}-{probe}={value}" for probe, value in zip(probes, values)),
                f"GINUX_FIXTURE: {name}-intact=1")]
            expected += ["GINUX_FIXTURE: span-unshare-files=1",
                         "GINUX_FIXTURE: unshare-console-range=1",
                         "GINUX_FIXTURE: cut-range-arguments-kept=1",
                         "GINUX_FIXTURE: protected-range-arguments-kept=1",
                         "GINUX_FIXTURE: span-range-arguments-kept=1"]
            check("protected descriptors survive close, dup, close-on-exec and close_range",
                  code == 0 and fixture == expected
                  and (work / "protected-console").read_bytes()
                  == b"P\n" * (len(steps) + len(ranges)), code, out)

        # Upstream owns cgroups in memory. Retain the public API and
        # containment regressions without requiring obsolete host files.
        cgroup_outside = work / "cgroup-outside"
        cgroup_outside.mkdir()
        sentinel = cgroup_outside / "sentinel"
        sentinel.write_bytes(b"preserve")
        (root / "sys/fs/cgroup").mkdir(parents=True, exist_ok=True)
        (root / "sys/fs/cgroup/escape").symlink_to(cgroup_outside)
        # A thread is a task of its process: getpid names the process from
        # every thread, the process's own pid still names the caller, and
        # setpgid and setsid act for the whole process.
        code, out = run("&-thread-identity", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("a thread acts for its process", code == 0 and fixture == [
            "GINUX_FIXTURE: thread-getpid-equals-main=1",
            "GINUX_FIXTURE: thread-gettid-differs=1", "GINUX_FIXTURE: thread-getpriority=20",
            "GINUX_FIXTURE: thread-prlimit=0", "GINUX_FIXTURE: thread-readlink-fd=1",
            "GINUX_FIXTURE: thread-setpgid-child=0",
            "GINUX_FIXTURE: thread-setpgid-child-group=1", "GINUX_FIXTURE: thread-setsid=1",
            "GINUX_FIXTURE: thread-session=1", "GINUX_FIXTURE: main-session=1",
            "GINUX_FIXTURE: setsid-child-exit=1", "GINUX_FIXTURE: setpgid-exited-child=0"]
              and "GINUX_NATIVE_CHECK: PASS" in out, code, out)

        code, out = run("layout-cgroup", configured)
        fixture = [line for line in out.splitlines() if line.startswith("GINUX_FIXTURE: ")]
        check("virtual cgroup mkdir and containment", code == 0 and fixture == [
            "GINUX_FIXTURE: mkdir=0", "GINUX_FIXTURE: procs-open-ok=1",
            "GINUX_FIXTURE: procs-write=2", "GINUX_FIXTURE: mkdir-again=-17",
            "GINUX_FIXTURE: mkdirat=0", "GINUX_FIXTURE: mkdirat-relative=0",
            "GINUX_FIXTURE: events-open-ok=1", "GINUX_FIXTURE: kill-open-ok=1",
            "GINUX_FIXTURE: mkdir-via-symlink=-2"]
            and sentinel.read_bytes() == b"preserve"
            and sorted(p.name for p in cgroup_outside.iterdir()) == ["sentinel"]
            and sorted(p.name for p in (root / "sys/fs/cgroup").iterdir()) == ["escape"], code, out)
    print("test-native-supervision: PASS")


if __name__ == "__main__":
    main()
