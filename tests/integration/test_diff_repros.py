"""Every minimised difftest repro, tests/diff/repros/NNNN.txt, as a permanent regression case (spec
M2 task 7): replayed against coreshard, each command must get the reply Redis gave when the repro
was saved, under the difftest's comparison rules. No Redis is needed to run these."""

from __future__ import annotations

import difftest
import minimize
import pytest

REPROS = sorted((difftest.REPO_ROOT / "tests" / "diff" / "repros").glob("[0-9][0-9][0-9][0-9].txt"))


@pytest.mark.parametrize("path", REPROS, ids=[path.stem for path in REPROS])
def test_repro_gets_the_replies_redis_gave(server, path):
    repro = minimize.load_repro(path)
    replies = difftest.replay(difftest.Server("coreshard", server.port), repro.commands, repro.mode)
    for number, (command, expected, actual) in enumerate(
        zip(repro.commands, repro.expected, replies, strict=True), 1
    ):
        assert difftest.same(command, expected, actual), (
            f"{path.name}, command {number}: {command!r}: Redis {expected!r}, coreshard {actual!r}"
        )
