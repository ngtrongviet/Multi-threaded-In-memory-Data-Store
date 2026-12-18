"""A raw-socket RESP2 client for the differential test (spec M2 task 1).

Written from the RESP2 protocol description alone, and deliberately independent of coreshard's
C++ parser, so a parser bug can't hide by sitting on both sides of the comparison. Replies come
back as typed tuples:

    ('+', b'OK')          simple string       ('$', b'v') / ('$', None)    bulk / null bulk
    (':', 5)              integer             ('*', [...]) / ('*', None)   array / null array
    ('-', 'ERR text')     error, with its full text (the comparison looks at the first word)

A server that closes the connection raises ConnectionError; one that stays silent for longer than
the timeout raises TimeoutError.
"""

from __future__ import annotations

import socket

Command = list[bytes]
Reply = tuple  # (kind, value), kind one of '+', '-', ':', '$', '*'


def encode(command: Command) -> bytes:
    """A command as a RESP array of bulk strings, which is what clients send."""
    parts = [b"*%d\r\n" % len(command)]
    for arg in command:
        parts.append(b"$%d\r\n%s\r\n" % (len(arg), arg))
    return b"".join(parts)


class RespClient:
    def __init__(self, host: str, port: int, timeout: float = 10.0) -> None:
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self._buf = bytearray()
        self._pos = 0  # start of the unread bytes in _buf

    def __enter__(self) -> RespClient:
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    def close(self) -> None:
        self._sock.close()

    def send(self, commands: list[Command]) -> None:
        """Sends a pipeline: all the commands in one write. Read their replies with read()."""
        self._sock.sendall(b"".join(encode(command) for command in commands))

    def call(self, *command: bytes) -> Reply:
        self.send([list(command)])
        return self.read()

    def read(self) -> Reply:
        """The next reply, waiting for it if necessary."""
        line = self._line()
        kind, rest = line[:1], line[1:]
        if kind == b"+":
            return ("+", rest)
        if kind == b"-":
            return ("-", rest.decode("utf-8", "replace"))
        if kind == b":":
            return (":", int(rest))
        if kind == b"$":
            length = int(rest)
            if length < 0:
                return ("$", None)
            data = self._take(length + 2)
            if data[-2:] != b"\r\n":
                raise ConnectionError(f"bulk string of {length} bytes not followed by CRLF")
            return ("$", data[:-2])
        if kind == b"*":
            count = int(rest)
            return ("*", None if count < 0 else [self.read() for _ in range(count)])
        raise ConnectionError(f"not a RESP2 reply: {line[:80]!r}")

    def _fill(self) -> None:
        del self._buf[: self._pos]  # drop what has been read, so the buffer stays small
        self._pos = 0
        chunk = self._sock.recv(1 << 16)
        if not chunk:
            raise ConnectionError("connection closed by the server")
        self._buf += chunk

    def _line(self) -> bytes:
        while (end := self._buf.find(b"\r\n", self._pos)) < 0:
            self._fill()
        line = bytes(self._buf[self._pos : end])
        self._pos = end + 2
        return line

    def _take(self, n: int) -> bytes:
        while len(self._buf) - self._pos < n:
            self._fill()
        data = bytes(self._buf[self._pos : self._pos + n])
        self._pos += n
        return data
