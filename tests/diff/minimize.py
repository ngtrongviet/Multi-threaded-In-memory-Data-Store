"""Delta debugging for difftest mismatches (spec M2 task 6), and the repro file format.

minimize() takes a stream whose last command mismatches. It tries removing the whole prefix
before that command, then halves of it, then quarters, and so on down to single commands, and
keeps every removal after which the mismatch still reproduces on a fresh keyspace.

A repro file, tests/diff/repros/NNNN.txt, stores the minimal stream as Python literals, which
load_repro() reads back with ast.literal_eval (never eval):

    # comment lines, one of them "# replay: pipeline" or "# replay: sequential"
    > [b'INCR', b'k12']     a command
    < (':', 1)              Redis's reply to it
    ! (':', 2)              coreshard's reply to the last command, the one that differed
"""

from __future__ import annotations

import ast
import re
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

Command = list[bytes]
MODES = ("pipeline", "sequential")


def minimize(commands: list[Command], reproduces: Callable[[list[Command]], bool]) -> list[Command]:
    """The smallest stream found that still ends in the mismatch. reproduces(candidate) replays a
    candidate on fresh servers and says whether its last command still mismatches."""
    *prefix, failing = commands
    chunk = len(prefix)
    while chunk >= 1:
        start, removed = 0, False
        while start < len(prefix):
            candidate = prefix[:start] + prefix[start + chunk :]
            if reproduces([*candidate, failing]):
                prefix, removed = candidate, True  # keep the removal; try the same position again
            else:
                start += chunk
        if chunk > 1:
            chunk //= 2
        elif not removed:
            break  # a full pass of single-command removals changed nothing
    return [*prefix, failing]


@dataclass
class Repro:
    commands: list[Command]
    expected: list[tuple]  # Redis's replies, one per command
    mode: str  # how to replay: "pipeline" (batches of up to 64) or "sequential"
    notes: list[str]


def save_repro(
    directory: Path,
    commands: list[Command],
    expected: list[tuple],
    actual_last: tuple,
    *,
    mode: str,
    notes: list[str],
) -> Path:
    """Writes the next free NNNN.txt in directory and returns its path."""
    directory.mkdir(parents=True, exist_ok=True)
    taken = [int(p.stem) for p in directory.glob("*.txt") if re.fullmatch(r"\d{4}", p.stem)]
    path = directory / f"{max(taken, default=0) + 1:04d}.txt"
    lines = [f"# coreshard difftest repro {path.stem}", *(f"# {note}" for note in notes)]
    lines.append(f"# replay: {mode}")
    lines.append("# '> ' a command, '< ' Redis's reply, '! ' coreshard's differing last reply")
    for command, reply in zip(commands, expected, strict=True):
        lines += [f"> {command!r}", f"< {reply!r}"]
    lines.append(f"! {actual_last!r}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return path


def load_repro(path: Path) -> Repro:
    commands: list[Command] = []
    expected: list[tuple] = []
    notes: list[str] = []
    mode = ""
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("# replay: "):
            mode = line.removeprefix("# replay: ").strip()
        elif line.startswith("#") or not line.strip():
            notes.append(line)
        elif line.startswith("> "):
            commands.append(ast.literal_eval(line[2:]))
        elif line.startswith("< "):
            expected.append(ast.literal_eval(line[2:]))
        elif not line.startswith("! "):  # "! " is coreshard's old reply: for reading only
            raise ValueError(f"{path}: unexpected line {line[:60]!r}")
    if mode not in MODES or not commands or len(commands) != len(expected):
        raise ValueError(f"{path}: needs a replay mode and one reply per command")
    return Repro(commands, expected, mode, notes)
