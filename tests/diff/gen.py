"""Seeded generator of command streams for the differential test (spec M2 task 2).

The same seed gives the same stream on any machine. Commands are drawn by weight from the spec's
command set, over 50 keys per stream (three of them binary), so commands keep colliding on the
same keys. Values mix integers at and around the int64 limits, strings that only look like
integers (+5, 007, " 1", 1e3, empty...), short words, binary with CR, LF and NUL, and 1-4 KiB
strings. About 5% of commands have a wrong number of arguments, and batches of 1 to 64 commands
exercise pipelining.

Two rules keep every reply deterministic, so two servers can be compared reply by reply:
- Every TTL that gets set is at least 1000 s (1,000,000 ms): nothing expires during a run.
  Zero, negative, malformed and overflowing amounts still appear; their replies don't depend on
  the clock. Expiry timing is covered by the FakeClock unit tests instead.
- Only the spec's commands and options appear. Options Redis has but coreshard leaves out of scope
  (SET GET/KEEPTTL/EXAT/PXAT, EXPIRE NX/XX/GT/LT, FLUSHALL ASYNC/SYNC) are never generated, nor
  are SELECT 1-15, QUIT, INFO, CONFIG, COMMAND and CLIENT.
"""

from __future__ import annotations

import random
from collections.abc import Iterator

Command = list[bytes]

KEYS_PER_STREAM = 50
MAX_BATCH = 64
WRONG_ARITY_RATE = 0.05

# Argument counts coreshard's command table accepts, the command name included:
# (fewest, most), None meaning no upper limit. MSET also needs whole key-value pairs.
ARGC: dict[bytes, tuple[int, int | None]] = {
    b"GET": (2, 2), b"SET": (3, None), b"MGET": (2, None), b"MSET": (3, None),
    b"DEL": (2, None), b"EXISTS": (2, None), b"INCR": (2, 2), b"DECR": (2, 2),
    b"INCRBY": (3, 3), b"DECRBY": (3, 3), b"APPEND": (3, 3), b"STRLEN": (2, 2),
    b"EXPIRE": (3, 3), b"PEXPIRE": (3, 3), b"TTL": (2, 2), b"PTTL": (2, 2),
    b"PERSIST": (2, 2), b"PING": (1, 2), b"ECHO": (2, 2), b"SELECT": (2, 2),
    b"DBSIZE": (1, 1), b"FLUSHALL": (1, 1),
}  # fmt: skip

# Relative weights. UNKNOWN stands for a name no Redis command has.
WEIGHTS: dict[bytes, float] = {
    b"SET": 14, b"GET": 12, b"MGET": 4, b"MSET": 4, b"DEL": 5, b"EXISTS": 4,
    b"INCR": 6, b"DECR": 3, b"INCRBY": 5, b"DECRBY": 3, b"APPEND": 5, b"STRLEN": 4,
    b"EXPIRE": 4, b"PEXPIRE": 3, b"TTL": 5, b"PTTL": 4, b"PERSIST": 3,
    b"PING": 2, b"ECHO": 2, b"SELECT": 1, b"UNKNOWN": 1,
    b"DBSIZE": 2, b"FLUSHALL": 0.2,
}  # fmt: skip
WHOLE_KEYSPACE = (b"DBSIZE", b"FLUSHALL")  # left out when several connections share the server

LIMITS = [b"9223372036854775807", b"-9223372036854775808", b"9223372036854775806",
          b"-9223372036854775807", b"-1", b"0", b"1"]  # fmt: skip
# Strings Redis's strict integer parser (string2ll) rejects.
NOT_INTEGERS = [b"+5", b"007", b" 1", b"1 ", b"1e3", b"", b"-0", b"0x1A", b"1.5", b"--1", b"-",
                b"9223372036854775808", b"-9223372036854775809"]  # fmt: skip
# TTL amounts at the edges of int64 arithmetic: "invalid expire time" errors, keys deleted at
# once (a deadline already due), or deadlines centuries away. None can expire during a run.
TTL_EXTREMES = [b"9223372036854775807", b"-9223372036854775808", b"9223372036854775",
                b"9223372036854776", b"-9223372036854775", b"-9223372036854776"]  # fmt: skip
SELECT_ARGS = [b"0", b"00", b"-1", b"16", b"abc", b"2147483648", b"-2147483649"]  # never 1-15
JUNK = [b"junk", b"extra", b"zzz"]  # extra arguments: words no command or option uses
UNKNOWN_NAMES = [b"NOPE", b"GETT", b"SETTT", b"FOOBAR"]
NASTY = b"\r\n\x00\xff $*:+-0123456789ab"  # bytes that matter to RESP framing


def arity_ok(command: Command) -> bool:
    """Whether coreshard's command table accepts this many arguments for the command."""
    name = command[0].upper()
    if name not in ARGC:
        return True  # an unknown command has no arity to get wrong
    fewest, most = ARGC[name]
    n = len(command)
    if n < fewest or (most is not None and n > most):
        return False
    return name != b"MSET" or n % 2 == 1


class Generator:
    """One stream of commands. prefix makes its keys disjoint from other streams' keys;
    whole_keyspace=False leaves out DBSIZE and FLUSHALL (concurrent mode)."""

    def __init__(self, seed: int, *, prefix: bytes = b"", whole_keyspace: bool = True) -> None:
        self.rng = random.Random(seed)
        self.keys = [prefix + b"k%d" % i for i in range(KEYS_PER_STREAM - 3)]
        self.keys += [prefix + b"bin\r\n", prefix + b"nul\x00", prefix + b"\xfe\xff"]
        self.names = [n for n in WEIGHTS if whole_keyspace or n not in WHOLE_KEYSPACE]
        self.weights = [WEIGHTS[n] for n in self.names]

    def batches(self, count: int) -> Iterator[list[Command]]:
        """count commands, in pipelines of 1 to 64."""
        left = count
        while left > 0:
            size = min(self.rng.randint(1, MAX_BATCH), left)
            yield [self.command() for _ in range(size)]
            left -= size

    def command(self) -> Command:
        r = self.rng
        name = r.choices(self.names, self.weights)[0]
        if name == b"UNKNOWN":
            command = [r.choice(UNKNOWN_NAMES)] + [self.key() for _ in range(r.randint(0, 2))]
        elif r.random() < WRONG_ARITY_RATE:
            command = [name] + self.wrong_args(name)
        else:
            command = [name] + self.args(name)
        command[0] = self.mixed_case(command[0])
        return command

    def args(self, name: bytes) -> list[bytes]:
        r = self.rng
        if name in (b"GET", b"INCR", b"DECR", b"STRLEN", b"TTL", b"PTTL", b"PERSIST"):
            return [self.key()]
        if name == b"SET":
            return self.set_args()
        if name in (b"MGET", b"DEL", b"EXISTS"):
            return [self.key() for _ in range(self.key_count())]
        if name == b"MSET":
            return [arg for _ in range(r.randint(1, 4)) for arg in (self.key(), self.value())]
        if name in (b"INCRBY", b"DECRBY"):
            return [self.key(), self.integer()]
        if name == b"APPEND":
            return [self.key(), self.value()]
        if name in (b"EXPIRE", b"PEXPIRE"):
            return [self.key(), self.ttl(millis=name == b"PEXPIRE")]
        if name == b"PING":
            return [] if r.random() < 0.5 else [self.value()]
        if name == b"ECHO":
            return [self.value()]
        if name == b"SELECT":
            return [r.choice(SELECT_ARGS)]
        return []  # DBSIZE, FLUSHALL

    def key_count(self) -> int:
        """Keys for MGET, DEL and EXISTS: 1 to 6 mostly, and one time in ten 7 to 100, so that in
        sn mode one command spans every shard (spec M4: "1-100 keys spread over all shards")."""
        r = self.rng
        return r.randint(7, 100) if r.random() < 0.1 else r.randint(1, 6)

    def set_args(self) -> list[bytes]:
        """SET key value [EX s | PX ms] [NX | XX], options in random order and letter case,
        sometimes with EX and PX, or NX and XX, together, or EX without its amount: errors."""
        r = self.rng
        groups: list[list[bytes]] = []
        u = r.random()
        if u < 0.25:
            groups.append([self.mixed_case(b"EX"), self.ttl(millis=False)])
        elif u < 0.45:
            groups.append([self.mixed_case(b"PX"), self.ttl(millis=True)])
        elif u < 0.48:
            groups.append([self.mixed_case(b"EX"), self.ttl(millis=False)])
            groups.append([self.mixed_case(b"PX"), self.ttl(millis=True)])
        u = r.random()
        if u < 0.15:
            groups.append([self.mixed_case(b"NX")])
        elif u < 0.30:
            groups.append([self.mixed_case(b"XX")])
        elif u < 0.32:
            groups += [[self.mixed_case(b"NX")], [self.mixed_case(b"XX")]]
        r.shuffle(groups)
        args = [self.key(), self.value()] + [arg for group in groups for arg in group]
        if r.random() < 0.02:
            args.append(self.mixed_case(b"EX"))
        return args

    def wrong_args(self, name: bytes) -> list[bytes]:
        """Arguments that make the count wrong: too few, or one too many."""
        r = self.rng
        if name == b"MSET":
            return [self.key()] if r.random() < 0.5 else [self.key(), self.value(), self.key()]
        if name == b"PING":
            return [self.value(), r.choice(JUNK)]
        fewest, most = ARGC[name]
        args = self.args(name)
        if fewest > 1 and (most is None or r.random() < 0.5):
            return args[: r.randint(0, fewest - 2)]
        return args + [r.choice(JUNK)]

    def key(self) -> bytes:
        return self.rng.choice(self.keys)

    def value(self) -> bytes:
        r = self.rng
        u = r.random()
        if u < 0.20:
            return b"%d" % r.randint(-100, 100)
        if u < 0.30:
            return r.choice(LIMITS)
        if u < 0.42:
            return r.choice(NOT_INTEGERS)
        if u < 0.65:
            return bytes(r.choices(b"abcdefghijklmnopqrstuvwxyz", k=r.randint(1, 12)))
        if u < 0.80:
            return bytes(r.choices(NASTY, k=r.randint(0, 24)))
        if u < 0.95:
            return r.randbytes(r.randint(0, 24))
        return bytes(r.choices(b"abcdefghijklmnopqrstuvwxyz0123456789", k=r.randint(1024, 4096)))

    def integer(self) -> bytes:
        """An increment for INCRBY or DECRBY."""
        r = self.rng
        u = r.random()
        if u < 0.60:
            return b"%d" % r.randint(-1000, 1000)
        if u < 0.85:
            return r.choice(LIMITS)
        return r.choice(NOT_INTEGERS)

    def ttl(self, *, millis: bool) -> bytes:
        """An EX/EXPIRE amount in seconds, or a PX/PEXPIRE one in milliseconds."""
        r = self.rng
        u = r.random()
        if u < 0.75:  # at least 1000 s
            seconds = r.randint(1000, 10_000_000)
            return b"%d" % (seconds * 1000 + r.randint(0, 999) if millis else seconds)
        if u < 0.85:  # already due: EXPIRE deletes the key at once, SET refuses the amount
            return r.choice([b"0", b"-1", b"%d" % -r.randint(2, 10**9)])
        if u < 0.93:
            return r.choice(NOT_INTEGERS)
        return r.choice(TTL_EXTREMES)

    def mixed_case(self, word: bytes) -> bytes:
        """Usually the word as it is; sometimes with letters flipped to the other case."""
        r = self.rng
        if r.random() < 0.7:
            return word
        return bytes(
            c ^ 0x20 if 0x61 <= (c | 0x20) <= 0x7A and r.random() < 0.5 else c for c in word
        )
