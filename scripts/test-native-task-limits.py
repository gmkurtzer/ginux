#!/usr/bin/env python3
"""Check that `ginux native` applies max_processes and max_threads (Linux/root)."""
import errno
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile

EAGAIN = -errno.EAGAIN
# Six processes and nine tasks, the first process included.
LIMITED = {
    "forks": 5, "fork-refusal": EAGAIN, "vfork-refusal": EAGAIN, "clone-refusal": EAGAIN,
    "clone3-refusal": EAGAIN, "threads": 3, "thread-refusal": EAGAIN,
    "zombie-refusal": EAGAIN, "after-reaping": 0, "pipe": 0, "done": 1,
}
DEFAULT = {"forks": 32, "vfork-refusal": 0, "clone-refusal": 0, "clone3-refusal": 0,
           "threads": 8, "zombie-refusal": 0, "after-reaping": 0, "done": 1}
# Four processes fork at the same time where only one more fits.
CASES = (
    ("limited", "[]", (6, 9), LIMITED),
    ("default", "[]", None, DEFAULT),
    ("race", '["race"]', (6, 64), {"race-most": 1, "done": 1}),
    # The first process and four that create threads leave one process place.
    ("fork-among-threads", '["fork", "threads"]', (6, 64),
     {"threads-meanwhile": 1, "forks-refused": 0, "done": 1}),
)


def main():
    if len(sys.argv) != 3 or os.geteuid() != 0:
        sys.exit("usage (as root): test-native-task-limits.py <ginux binary> <task limits fixture>")
    binary, fixture = (Path(argument).resolve() for argument in sys.argv[1:])
    template = Path(__file__).resolve().parent.parent / "config/instance-gate5.toml"
    with tempfile.TemporaryDirectory(prefix="ginux-task-limits-") as directory:
        work = Path(directory)
        work.chmod(0o755)
        shutil.copyfile(binary, work / "ginux")
        (work / "ginux").chmod(0o755)
        root = work / "root"
        (root / "bin").mkdir(parents=True)
        shutil.copyfile(fixture, root / "bin/bash")
        (root / "bin/bash").chmod(0o755)
        for control in ("paranoid", "selective"):
            for name, arguments, limits, expected in CASES:
                process = "" if limits is None else (
                    "max_processes = {}\nmax_threads = {}\n".format(*limits))
                config = work / "config.toml"
                config.write_text(template.read_text().replace(
                    'control = "paranoid"', f'control = "{control}"').replace(
                    "args = []", f"args = {arguments}")
                    + f'\n[contract.process]\n{process}signals = ["*"]\n')
                result = subprocess.run(
                    [work / "ginux", "native", config, root, "configured"],
                    stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                    timeout=60)
                text = result.stdout.decode(errors="replace")
                # The audit shares the stream, so a line can start inside another.
                values = {key: int(value) for key, value in
                          re.findall(r"LIMITS: ([a-z0-9-]+)=(-?\d+)", text)}
                wrong = {key: (values.get(key), value) for key, value in expected.items()
                         if values.get(key) != value}
                if wrong or result.returncode != 0:
                    sys.exit(f"{control} {name}: status {result.returncode}, "
                             f"(got, expected) {wrong}\n{text[-4000:]}")
                print(f"PASS native-task-limits {control} {name}")


main()
