"""Wire version 5, step V2a: what planckd says it is, it says on every surface.

Starts a real planckd and reads its identity three ways, with nothing of
planck's in between: off a feed datagram, out of a LoginAccepted and out of
a SnapshotBegin. All three must name the history, generation and epoch the
daemon printed when it started. A managed venue is created, stopped and
resumed. An unmanaged one must name no venue and still name its start.
"""
import re
import signal
import socket
import struct
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path

VERSION = 5
# The layouts in include/planck/wire/, little-endian with no padding.
PACKET_HEADER = struct.Struct("<QHHHHQQQQ")
LOGIN_REQUEST = struct.Struct("<HBBHHIIQQQQQQ")
LOGIN_ACCEPTED = struct.Struct("<HBBHHQQQQQQQ")
SNAPSHOT_REQUEST = struct.Struct("<HBBHH")
SNAPSHOT_BEGIN = struct.Struct("<HBBHHQIIQQQQ")
TYPE_LOGIN_REQUEST = 0x01
TYPE_LOGIN_ACCEPTED = 0x02
TYPE_SNAPSHOT_REQUEST = 0x50
TYPE_SNAPSHOT_BEGIN = 0x52


def endpoint(text, label):
    host, port = re.search(label + r" (127\.0\.0\.1):(\d+)", text).groups()
    return host, int(port)


def exactly(sock, count):
    data = b""
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise RuntimeError(f"connection closed after {len(data)} of {count} bytes")
        data += chunk
    return data


def on_the_feed(sock):
    """(venue, epoch, stream) from the next datagram. A quiet venue sends heartbeats."""
    sock.settimeout(10)
    data, _ = sock.recvfrom(2048)
    fields = PACKET_HEADER.unpack(data[:PACKET_HEADER.size])
    if fields[3] != VERSION:
        raise RuntimeError(f"feed datagram in version {fields[3]}")
    return fields[5:8], fields[8], fields[2]


def at_login(address):
    with socket.create_connection(address, timeout=10) as sock:
        sock.sendall(LOGIN_REQUEST.pack(LOGIN_REQUEST.size, TYPE_LOGIN_REQUEST, 0, VERSION, 0,
                                        1, 0, 0, 0, 0, 0, 0, 0))
        fields = LOGIN_ACCEPTED.unpack(exactly(sock, LOGIN_ACCEPTED.size))
    if fields[0] != LOGIN_ACCEPTED.size or fields[1] != TYPE_LOGIN_ACCEPTED:
        raise RuntimeError(f"the login was answered with type {fields[1]:#x}")
    return fields[9:12], fields[5]


def at_recovery(address, stream):
    with socket.create_connection(address, timeout=10) as sock:
        sock.sendall(SNAPSHOT_REQUEST.pack(SNAPSHOT_REQUEST.size, TYPE_SNAPSHOT_REQUEST, 0,
                                           VERSION, stream))
        fields = SNAPSHOT_BEGIN.unpack(exactly(sock, SNAPSHOT_BEGIN.size))
    if fields[0] != SNAPSHOT_BEGIN.size or fields[1] != TYPE_SNAPSHOT_BEGIN:
        raise RuntimeError(f"the snapshot request was answered with type {fields[1]:#x}")
    return fields[8:11], fields[11]


def run(bin_dir, work, name, *extra):
    """Start planckd, read its identity off all three surfaces, stop it cleanly."""
    feed = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    feed.bind(("127.0.0.1", 0))
    # planckd takes port 0 here to mean no recovery service, so find a port
    # that is free now and name it.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        recovery_port = probe.getsockname()[1]
    log = work / f"{name}.log"
    # Not under stdbuf, though the output goes to a file. stdbuf works by
    # LD_PRELOAD, and a build with AddressSanitizer refuses to start behind
    # another preloaded library. planckd flushes what it prints as it starts.
    with log.open("xb") as stream:
        daemon = sp.Popen(
            [bin_dir / "planckd", "--shards", "1", "--symbols", "1",
             "--band-ticks", "4096", "--orders", "1024", "--huge", "off", "--idle", "sleep",
             "--listen", "127.0.0.1:0", "--retransmit", "127.0.0.1:0",
             "--recovery", f"127.0.0.1:{recovery_port}",
             "--feed", f"127.0.0.1:{feed.getsockname()[1]}",
             *extra],
            stdin=sp.DEVNULL, stdout=stream, stderr=sp.STDOUT)
    try:
        text = ""
        deadline = time.monotonic() + 30
        while "\nready\n" not in text:
            if daemon.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError(f"{name}: planckd did not start:\n{log.read_text()}")
            time.sleep(0.02)
            text = log.read_text()

        feed_venue, feed_epoch, stream_id = on_the_feed(feed)
        login_venue, login_epoch = at_login(endpoint(text, "order entry on"))
        recovery_venue, recovery_epoch = at_recovery(endpoint(text, "feed recovery on"),
                                                    stream_id)
        said = {"feed": (feed_venue, feed_epoch), "login": (login_venue, login_epoch),
                "recovery": (recovery_venue, recovery_epoch)}
        if len(set(said.values())) != 1:
            raise RuntimeError(f"{name}: the surfaces disagree: {said}")

        daemon.send_signal(signal.SIGTERM)
        if daemon.wait(timeout=30) != 0:
            raise RuntimeError(f"{name}: planckd did not stop cleanly:\n{log.read_text()}")
        printed = re.search(r"^identity history=(\w{16})(\w{16}) generation=(\d+) epoch=(\d+)$",
                            text, re.M)
        return feed_venue, feed_epoch, printed
    finally:
        feed.close()
        if daemon.poll() is None:
            daemon.kill()
            daemon.wait()


def expect_printed(name, venue, epoch, printed):
    if printed is None:
        raise RuntimeError(f"{name}: planckd printed no identity line")
    high, low, generation, said_epoch = printed.groups()
    wanted = (int(high, 16), int(low, 16), int(generation))
    if venue != wanted or epoch != int(said_epoch):
        raise RuntimeError(f"{name}: printed {wanted} epoch {said_epoch}, "
                           f"sent {venue} epoch {epoch}")


def test(bin_dir, work):
    journal = work / "venue"
    journal.mkdir()
    managed = ("--journal", journal, "--durable")

    venue1, epoch1, printed = run(bin_dir, work, "create", *managed, "--identity", "create")
    expect_printed("create", venue1, epoch1, printed)
    if venue1[2] != 1 or venue1[0] | venue1[1] == 0 or epoch1 == 0:
        raise RuntimeError(f"create: not a first generation: {venue1} epoch {epoch1}")

    venue2, epoch2, printed = run(bin_dir, work, "resume", *managed, "--identity", "resume")
    expect_printed("resume", venue2, epoch2, printed)
    if venue2[:2] != venue1[:2] or venue2[2] != 2 or epoch2 in (0, epoch1):
        raise RuntimeError(f"resume: {venue1} epoch {epoch1} became {venue2} epoch {epoch2}")

    venue3, epoch3, printed = run(bin_dir, work, "unmanaged")
    if printed is not None or venue3 != (0, 0, 0):
        raise RuntimeError(f"unmanaged: named a venue: {venue3}")
    if epoch3 in (0, epoch1, epoch2):
        raise RuntimeError(f"unmanaged: epoch {epoch3} does not name this start")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        test(Path(sys.argv[1]).resolve(), Path(tmp))
        print("PASS wire identity")
