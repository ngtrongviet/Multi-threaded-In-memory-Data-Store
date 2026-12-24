"""Integration tests (spec M1): coreshard-server as a real process, driven over TCP by redis-py
and, where the exact bytes on the wire matter, by plain sockets."""

from __future__ import annotations

import os
import socket
import struct
import time
from concurrent.futures import ThreadPoolExecutor

import pytest
import redis

TEN_MIB = 10 * 1024 * 1024


def connect(server) -> socket.socket:
    return socket.create_connection((server.host, server.port), timeout=10)


def read_until_closed(sock: socket.socket) -> bytes:
    """Everything the server sends until it closes the connection."""
    chunks = []
    while chunk := sock.recv(65536):
        chunks.append(chunk)
    return b"".join(chunks)


# Spec: round trips.
def test_round_trips_for_every_command_family(client):
    assert client.ping() is True
    assert client.echo(b"hello") == b"hello"

    assert client.set(b"k", b"v") is True
    assert client.get(b"k") == b"v"
    assert client.get(b"missing") is None
    assert client.set(b"k", b"other", nx=True) is None  # NX: k exists
    assert client.set(b"fresh", b"v", xx=True) is None  # XX: fresh doesn't
    assert client.mset({b"a": b"1", b"b": b"2"}) is True
    assert client.mget([b"a", b"b", b"missing"]) == [b"1", b"2", None]
    assert client.exists(b"a", b"a", b"missing") == 2
    assert client.delete(b"a", b"a") == 1

    # redis-py's incr() and decr() send INCRBY and DECRBY, so INCR and DECR go out by name.
    assert client.execute_command("INCR", b"n") == 1
    assert client.incrby(b"n", 41) == 42
    assert client.execute_command("DECR", b"n") == 41
    assert client.decrby(b"n", 40) == 1
    assert client.append(b"s", b"Hello") == 5
    assert client.append(b"s", b" World") == 11
    assert client.strlen(b"s") == 11

    assert client.set(b"t", b"v", ex=100) is True
    assert client.ttl(b"t") == 100
    assert 0 < client.pttl(b"t") <= 100_000
    assert client.persist(b"t") is True
    assert client.ttl(b"t") == -1
    assert client.expire(b"t", 50) is True
    assert client.pexpire(b"t", 50_000) is True
    assert client.ttl(b"missing") == -2

    assert client.dbsize() == 5  # k, b, n, s, t
    assert client.flushall() is True
    assert client.dbsize() == 0


def test_values_and_keys_are_binary_safe(client):
    key = b"bin\r\nkey\0"
    value = bytes(range(256)) + b"\r\n\0" * 100
    assert client.set(key, value) is True
    assert client.get(key) == value


def test_errors_reach_redis_py_as_response_errors(client):
    client.set(b"word", b"abc")
    with pytest.raises(redis.ResponseError, match="value is not an integer or out of range"):
        client.execute_command("INCR", b"word")
    with pytest.raises(redis.ResponseError, match="unknown command 'NOPE'"):
        client.execute_command("NOPE")
    with pytest.raises(redis.ResponseError, match="wrong number of arguments for 'get' command"):
        client.execute_command("GET")
    assert client.ping() is True  # an error reply leaves the connection usable


def test_client_compatibility_stubs(server, client):
    # redis-py itself sent CLIENT SETINFO when it connected; these go through its API.
    assert client.client_setname("integration") is True
    assert client.config_get("save") == {}
    assert "coreshard_version" in client.info()
    with connect(server) as sock:
        sock.sendall(b"COMMAND DOCS\r\nSELECT 0\r\nQUIT\r\n")
        assert read_until_closed(sock) == b"*0\r\n+OK\r\n+OK\r\n"


# Spec: 10,000 pipelined commands. transaction=False matters: redis-py wraps a pipeline in
# MULTI/EXEC by default, and transactions are one of the spec's non-goals.
def test_ten_thousand_pipelined_commands(client):
    with client.pipeline(transaction=False) as pipe:
        for i in range(10_000):
            pipe.set(f"key:{i}".encode(), str(i).encode())
            pipe.execute_command("INCR", b"counter")
        replies = pipe.execute()
    assert replies[0::2] == [True] * 10_000
    assert replies[1::2] == list(range(1, 10_001))  # replies come back in request order
    with client.pipeline(transaction=False) as pipe:
        for i in range(10_000):
            pipe.get(f"key:{i}".encode())
        assert pipe.execute() == [str(i).encode() for i in range(10_000)]


# Spec M5 task 6: active expiry. Keys whose time is up leave the keyspace with nobody reading
# them, so DBSIZE drops by itself; nothing is sent while they expire.
def test_keys_expire_without_being_read(client):
    with client.pipeline(transaction=False) as pipe:
        for i in range(1_000):
            pipe.set(f"short:{i}".encode(), b"v", px=100)
        pipe.set(b"long", b"v")
        pipe.execute()
    assert client.dbsize() == 1_001
    time.sleep(0.6)  # 100 ms to expire, then at most 100 ms until every loop has looked
    assert client.dbsize() == 1
    assert client.get(b"long") == b"v"


# Spec: a 10 MB value.
def test_ten_megabyte_value(client):
    value = os.urandom(TEN_MIB)
    assert client.set(b"big", value) is True
    assert client.strlen(b"big") == TEN_MIB
    assert client.get(b"big") == value
    assert client.append(b"big", b"!") == TEN_MIB + 1


# Spec: 500 concurrent connections. All 500 stay open while 50 threads use them.
def test_five_hundred_concurrent_connections(make_client):
    clients = [make_client() for _ in range(500)]
    assert all(c.ping() for c in clients)

    def work(index: int) -> bytes | None:
        c = clients[index]
        for _ in range(20):
            c.execute_command("INCR", b"shared")
        c.set(f"own:{index}".encode(), str(index).encode())
        return c.get(f"own:{index}".encode())

    with ThreadPoolExecutor(max_workers=50) as pool:
        assert list(pool.map(work, range(500))) == [str(i).encode() for i in range(500)]
    assert clients[0].get(b"shared") == b"10000"
    assert clients[0].dbsize() == 501
    assert all(c.ping() for c in clients)  # every connection is still open


# Spec: a client that disconnects mid-pipeline. One leaves with an orderly close (FIN), one with
# a reset (RST), and one in the middle of a command; the server keeps serving everyone else.
def test_server_survives_clients_that_leave_mid_pipeline(server, client):
    for reset in (False, True):
        sock = connect(server)
        sock.sendall(b"INCR n\r\n" * 10_000)
        if reset:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        sock.close()
    sock = connect(server)
    sock.sendall(b"*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$100\r\nonly part of the value")
    sock.close()
    assert client.ping() is True
    assert 0 <= int(client.get(b"n") or 0) <= 20_000
    assert client.get(b"k") is None  # the unfinished SET never ran


def test_server_survives_a_client_that_leaves_during_a_large_reply(server, client):
    client.set(b"big", b"x" * TEN_MIB)
    sock = connect(server)
    sock.sendall(b"GET big\r\nGET big\r\n")
    sock.close()  # the server's send then fails with EPIPE or ECONNRESET
    assert client.ping() is True


# Spec edge case: a client that never reads its replies is closed once 64 MB are waiting.
def test_client_that_never_reads_is_closed_at_the_output_cap(server, client):
    client.set(b"big", b"x" * TEN_MIB)
    with connect(server) as sock:
        sock.sendall(b"GET big\r\n" * 12)  # 120 MiB of replies, if they were all produced
        time.sleep(2)  # meanwhile the server reaches its 64 MiB cap and closes the connection
        received = read_until_closed(sock)  # only what the kernel's buffers were holding
    assert len(received) < 64 * 1024 * 1024
    assert client.ping() is True


def test_quit_replies_then_closes_and_runs_nothing_after_it(server, client):
    with connect(server) as sock:
        sock.sendall(b"PING\r\nQUIT\r\nSET never ran\r\n")
        assert read_until_closed(sock) == b"+PONG\r\n+OK\r\n"
    assert client.exists(b"never") == 0


def test_protocol_error_replies_then_closes(server):
    with connect(server) as sock:
        sock.sendall(b"PING\r\n*1\r\n$abc\r\n")
        assert read_until_closed(sock) == b"+PONG\r\n-ERR Protocol error: invalid bulk length\r\n"


def test_inline_commands_work_as_from_telnet(server):
    with connect(server) as sock:
        sock.sendall(b"SET greeting hello\r\nGET greeting\r\nQUIT\r\n")
        assert read_until_closed(sock) == b"+OK\r\n$5\r\nhello\r\n+OK\r\n"
