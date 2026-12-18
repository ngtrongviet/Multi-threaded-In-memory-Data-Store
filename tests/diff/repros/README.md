# Difftest repros

Each `NNNN.txt` here is a minimised command stream on which coreshard once answered differently
from Redis, written by `tests/diff/difftest.py` when it found the mismatch. Lines starting `> `
are commands, `< ` the reply Redis gave to the command above, and `! ` coreshard's differing
reply to the last command at the time. All three are Python literals.

`tests/integration/test_diff_repros.py` replays every file against coreshard on each test run, so
a fixed bug stays fixed. A repro stays here after its fix; the bugs it records are logged in
[`docs/TESTING.md`](../../../docs/TESTING.md).
