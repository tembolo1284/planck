"""Wire version 5, step V2: an order entry client trades with one venue only.

planck-client against a real planckd that has an identity. The client must
say which venue it logged in to, in the words planckd used for itself, and
print on the way out the options that hold the next client to that start.
Given them back, it is let in and sent its earlier reports. Told to expect
another history, a later generation, or this generation under another
epoch, it is turned away by the venue, says why, and sends no order. After
the venue starts again, the options the first client left are still good,
and the client says the venue has restarted.

Then the script plays a venue itself: one that lets everybody in, as a
venue that is not the right one might. It answers the login as the venue
that was replaced, as a twin, as another history and as a venue with no
identity. The client must refuse each by its own judgement, say why, log
out and send no order.

Last, a venue with no identity: the client trades with it only when told
to allow one.
"""
import re
import signal
import socket
import struct
import subprocess as sp
import sys
import tempfile
import threading
import time
from pathlib import Path

# include/planck/wire/order_entry.hpp, little-endian with no padding.
# LoginRequest: length, type, reserved, version, reserved, client id,
# reserved, token, epoch, next report, then the venue it knows of.
LOGIN_REQUEST = struct.Struct("<HBBHHIIQQQQQQ")
# LoginAccepted: length, type, reserved, session, idle timeout, epoch, next
# report, live from, last client order id, then the venue that answers.
LOGIN_ACCEPTED = struct.Struct("<HBBHHQQQQQQQ")
TYPE_LOGIN_ACCEPTED = 0x02
TYPE_LOGOUT = 0x05
TYPE_NEW_ORDER = 0x10
IDENTITY = r"history=(\w{16})(\w{16}) generation=(\d+) epoch=(\d+)"
ORDER = b"sell 1 10 1000\n"


def expect(condition, what, text=""):
    if not condition:
        raise RuntimeError(f"{what}\n{text}")


def wait_for(log, pattern, what, process, seconds=30):
    deadline = time.monotonic() + seconds
    while True:
        found = re.findall(pattern, log.read_text(), re.M)
        if found:
            return found[-1]
        if time.monotonic() > deadline or process.poll() is not None:
            raise RuntimeError(f"{what}:\n{log.read_text()}")
        time.sleep(0.02)


class Venue:
    """One planckd."""

    def __init__(self, bin_dir, work):
        self.bin_dir = bin_dir
        self.work = work
        self.daemon = None
        self.log = None
        self.order_port = 0
        self.starts = 0

    def start(self, *extra):
        self.starts += 1
        self.log = self.work / f"planckd{self.starts}.log"
        # Not under stdbuf: it works by LD_PRELOAD, and a build with
        # AddressSanitizer will not start behind another preloaded library.
        with self.log.open("xb") as stream:
            self.daemon = sp.Popen(
                [self.bin_dir / "planckd", "--shards", "1", "--symbols", "1",
                 "--band-ticks", "4096", "--orders", "1024", "--huge", "off", "--idle", "sleep",
                 "--listen", "127.0.0.1:0", "--retransmit", "127.0.0.1:0",
                 "--feed", "127.0.0.1:9", *extra],
                stdin=sp.DEVNULL, stdout=stream, stderr=sp.STDOUT)
        wait_for(self.log, r"^ready$", "planckd did not start", self.daemon)
        text = self.log.read_text()
        self.order_port = int(re.search(r"order entry on 127\.0\.0\.1:(\d+)", text).group(1))
        printed = re.search(r"^identity " + IDENTITY + "$", text, re.M)
        return printed.groups() if printed else None

    def stop(self):
        self.daemon.send_signal(signal.SIGTERM)
        if self.daemon.wait(timeout=30) != 0:
            raise RuntimeError(f"planckd did not stop cleanly:\n{self.log.read_text()}")
        self.daemon = None
        return self.log.read_text()

    def kill(self):
        if self.daemon is not None and self.daemon.poll() is None:
            self.daemon.kill()
            self.daemon.wait()


def client(bin_dir, port, *options, orders=ORDER):
    """Run planck-client to the end: (exit status, everything it printed)."""
    done = sp.run([bin_dir / "planck-client", "--connect", f"127.0.0.1:{port}",
                   "--client-id", "1", *options],
                  input=orders, stdout=sp.PIPE, stderr=sp.STDOUT, timeout=60, check=False)
    return done.returncode, done.stdout.decode()


def left_at(text):
    """The options a client printed as it left, as a list."""
    found = re.search(r"^left at (.+)$", text, re.M)
    expect(found, "the client did not say where it left", text)
    return found.group(1).split()


def traded(text):
    return re.search(r"^accepted client_order_id=\d+ ", text, re.M) is not None


def managed(bin_dir, work):
    venue = Venue(bin_dir, work)
    journal = work / "venue"
    journal.mkdir()
    state = ("--journal", journal, "--durable")
    try:
        first = venue.start(*state, "--identity", "create")
        expect(first is not None, "planckd printed no identity line")
        history = first[0] + first[1]
        port = venue.order_port

        # Told nothing, the client takes the venue that answers and says which.
        status, text = client(bin_dir, port)
        said = re.search(r"^venue " + IDENTITY + "$", text, re.M)
        expect(status == 0 and said and said.groups() == first and traded(text),
               f"the client did not trade with {first} and say so", text)
        left = left_at(text)
        expect(left[:2] == ["--epoch", first[3]] and
               left[4:] == ["--history", history, "--generation", first[2]],
               f"the client left at {left}", text)

        # Given back what it left, it is the same client of the same start.
        back = [("1" if at > 0 and left[at - 1] == "--next-report" else word)
                for at, word in enumerate(left)]
        status, text = client(bin_dir, port, *back, orders=b"")
        expect(status == 0 and re.search(r"^earlier #1: accepted client_order_id=1 ", text, re.M),
               "the client was not sent its earlier reports", text)
        expect("restarted" not in text, "the same start was called a restart", text)

        # Told to expect something this venue is not, it is turned away by
        # the venue, says what that means, and sends nothing.
        other = f"{int(history, 16) ^ 1:032x}"
        for options, reason, means in (
                (("--history", other), "WrongVenue", "is not the history --history names"),
                (("--history", history, "--generation", "2"), "StaleVenue",
                 "is an earlier generation than 2. It has been replaced"),
                (("--history", history, "--generation", "1",
                  "--epoch", str(int(first[3]) + 1)), "TwinVenue",
                 "is generation 1 under another epoch than")):
            status, text = client(bin_dir, port, *options)
            expect(status == 1 and f"login rejected reason={reason}\n" in text and
                   means in text and not traded(text) and "logged in" not in text,
                   f"{' '.join(options)}: not turned away as {reason}", text)

        # The venue starts again. What the first client left still names
        # this history, and an earlier generation of it than the venue's.
        venue.stop()
        second = venue.start(*state, "--identity", "resume")
        expect(second[:2] == first[:2] and int(second[2]) == 2, f"resume: {second}")
        status, text = client(bin_dir, venue.order_port, *left)
        said = re.search(r"^venue " + IDENTITY + "$", text, re.M)
        expect(status == 0 and said and said.groups() == second and traded(text),
               "the client did not follow the venue through its restart", text)
        expect(f"the venue has restarted since epoch {first[3]}" in text,
               "the client did not say the venue had restarted", text)
        expect(left_at(text)[4:] == ["--history", history, "--generation", "2"],
               "the client did not leave at the new generation", text)
        # Nobody was turned away from this start, so it has nothing to warn of.
        expect("WARNING" not in venue.stop(), "the venue warned of a client it let in")
        return first
    finally:
        venue.kill()


class Pretender:
    """A venue that lets anybody in, and says it is whoever it is told to be."""

    def __init__(self):
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.asked = None
        self.after = []
        self.thread = None

    def answer_as(self, identity, epoch):
        self.asked = None
        self.after = []
        self.thread = threading.Thread(target=self.serve, args=(identity, epoch), daemon=True)
        self.thread.start()

    def serve(self, identity, epoch):
        connection, _ = self.listener.accept()
        with connection:
            connection.settimeout(20)
            data = b""
            while len(data) < LOGIN_REQUEST.size:
                chunk = connection.recv(4096)
                if not chunk:
                    return
                data += chunk
            self.asked = LOGIN_REQUEST.unpack(data[:LOGIN_REQUEST.size])
            data = data[LOGIN_REQUEST.size:]
            connection.sendall(LOGIN_ACCEPTED.pack(LOGIN_ACCEPTED.size, TYPE_LOGIN_ACCEPTED, 0,
                                                   7, 0, epoch, 1, 1, 0, *identity))
            # Everything the client goes on to say, by message type.
            try:
                while True:
                    chunk = connection.recv(4096)
                    if not chunk:
                        break
                    data += chunk
            except (socket.timeout, ConnectionError):
                pass
            while len(data) >= 4:
                length, kind = struct.unpack_from("<HB", data)
                self.after.append(kind)
                data = data[max(length, 4):]

    def said(self):
        self.thread.join(timeout=30)
        return self.asked, self.after

    def close(self):
        self.listener.close()


def pretended(bin_dir, first):
    """The client's own judgement, of a venue that does not judge."""
    history = first[0] + first[1]
    high, low = int(first[0], 16), int(first[1], 16)
    kept = ("--history", history, "--generation", "3", "--epoch", "30")
    venue = Pretender()
    try:
        for options, identity, epoch, why in (
                (kept, (high, low, 2), 20, "it is an earlier generation than the one followed"),
                (kept, (high, low, 3), 31, "it is the generation followed under another epoch"),
                (("--history", history), (high, low ^ 1, 1), 5,
                 "it is not the history followed"),
                (("--history", history), (0, 0, 0), 5, "it is not the history followed"),
                ((), (0, 0, 0), 5, "it has no identity, and --allow-unmanaged was not given")):
            venue.answer_as(identity, epoch)
            status, text = client(bin_dir, venue.port, *options)
            asked, after = venue.said()
            name = f"answered as {identity} epoch {epoch} to {' '.join(options) or 'no options'}"
            expect(status == 1 and "planck-client: not trading with this venue. It answered "
                   "with " in text and why in text, f"{name}: the client did not refuse", text)
            expect("logged in" not in text and "left at" not in text,
                   f"{name}: the client behaved as if it were logged in", text)
            expect(TYPE_NEW_ORDER not in after, f"{name}: the client sent its order: {after}")
            expect(after == [TYPE_LOGOUT], f"{name}: the client did not just log out: {after}")
            if options == kept:
                expect(asked[10:13] == (high, low, 3) and asked[8] == 30,
                       f"{name}: the login did not say what the client expects: {asked}")

        # And a later generation of the history it expects is the venue
        # started again: that one it takes.
        venue.answer_as((high, low, 4), 40)
        status, text = client(bin_dir, venue.port, *kept, "--linger", "0", orders=b"")
        _, after = venue.said()
        expect(status == 0 and f"venue history={history} generation=4 epoch=40\n" in text,
               "the client refused a later generation of its own history", text)
        expect(left_at(text) == ["--epoch", "40", "--next-report", "1", "--history", history,
                                 "--generation", "4"], "it did not leave at that start", text)
        expect(after == [TYPE_LOGOUT], f"it did not log out: {after}")
    finally:
        venue.close()


def unmanaged(bin_dir, work, first):
    venue = Venue(bin_dir, work)
    try:
        expect(venue.start() is None, "an unmanaged venue printed an identity")
        port = venue.order_port
        status, text = client(bin_dir, port)
        expect(status == 1 and "It answered with no identity: it has no identity, and "
               "--allow-unmanaged was not given" in text and not traded(text),
               "the client traded with an unmanaged venue unasked", text)

        status, text = client(bin_dir, port, "--allow-unmanaged")
        expect(status == 0 and traded(text) and "venue " not in text,
               "the client did not trade with an unmanaged venue when told to", text)
        left = left_at(text)
        expect(len(left) == 4 and left[0] == "--epoch" and left[2] == "--next-report",
               f"an unmanaged venue has no history to leave at: {left}", text)

        # An unmanaged venue is no history's venue, and says so itself.
        status, text = client(bin_dir, port, "--history", first[0] + first[1])
        expect(status == 1 and "login rejected reason=WrongVenue\n" in text and
               "or it has no identity at all" in text and not traded(text),
               "an unmanaged venue answered to a history", text)

        for bad, word in ((("--generation", "3"), "--generation: needs --history"),
                          (("--history", "abc"), "--history: expected the 32 hexadecimal"),
                          (("--history", first[0] + first[1], "--allow-unmanaged"),
                           "--allow-unmanaged: an unmanaged venue has no history")):
            status, text = client(bin_dir, port, *bad)
            expect(status == 2 and word in text, f"{' '.join(bad)} was not refused", text)
        log = venue.stop()
        expect(len(re.findall(r"WARNING", log)) == 0, "the venue warned of nothing real", log)
    finally:
        venue.kill()


def test(bin_dir, work):
    for name in ("managed", "unmanaged"):
        (work / name).mkdir()
    first = managed(bin_dir, work / "managed")
    pretended(bin_dir, first)
    unmanaged(bin_dir, work / "unmanaged", first)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        test(Path(sys.argv[1]).resolve(), Path(tmp))
        print("PASS client following")
