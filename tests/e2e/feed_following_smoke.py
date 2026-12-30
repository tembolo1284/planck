"""Wire version 5, step V2: a feed subscriber believes one venue and no other.

Starts a real planckd with an identity and a real planck-mdtap beside it.
The tap must say which venue it follows, in the words planckd used for
itself. The venue is then stopped and resumed on the same ports: the tap
must notice the new generation, say so, and take its books again from the
recovery service.

The script then plays the venues a tap must not believe, by sending
datagrams of its own to the tap's port: the generation that was replaced, a
twin of the one followed, another history, and a venue with no identity.
Each carries a sequence number far ahead, so a tap that believed one would
go looking for what it had missed. The tap must refuse each, warn, and stay
with the venue it follows.

Last come taps that were told what to expect: one given the start the first
tap left at, which must show an order placed through planck-client, and
others that meet something else. Then the one-shot --snapshot and
--replay-from, and a tap that meets an unmanaged venue it was not told to
allow.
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
# include/planck/wire/market_data.hpp, little-endian with no padding:
# sequence, count, stream, version, reserved, history high and low,
# generation, epoch.
PACKET_HEADER = struct.Struct("<QHHHHQQQQ")
IDENTITY = r"history=(\w{16})(\w{16}) generation=(\d+) epoch=(\d+)"


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def wait_for(log, pattern, what, process=None, seconds=30):
    """The last match of `pattern` in the log, once there is one."""
    deadline = time.monotonic() + seconds
    while True:
        found = re.findall(pattern, log.read_text(), re.M)
        if found:
            return found[-1]
        if time.monotonic() > deadline or (process and process.poll() is not None):
            raise RuntimeError(f"{what}:\n{log.read_text()}")
        time.sleep(0.02)


class Venue:
    """One planckd. The ports are chosen once, so a restart is found again."""

    def __init__(self, bin_dir, work):
        self.bin_dir = bin_dir
        self.work = work
        self.feed_port = free_port(socket.SOCK_DGRAM)
        self.recovery_port = free_port(socket.SOCK_STREAM)
        self.daemon = None
        self.order_port = 0
        self.starts = 0

    def start(self, *extra):
        self.starts += 1
        log = self.work / f"planckd{self.starts}.log"
        # Not under stdbuf: it works by LD_PRELOAD, and a build with
        # AddressSanitizer will not start behind another preloaded library.
        with log.open("xb") as stream:
            self.daemon = sp.Popen(
                [self.bin_dir / "planckd", "--shards", "1", "--symbols", "1",
                 "--band-ticks", "4096", "--orders", "1024", "--huge", "off", "--idle", "sleep",
                 "--listen", "127.0.0.1:0", "--retransmit", "127.0.0.1:0",
                 "--recovery", f"127.0.0.1:{self.recovery_port}",
                 "--feed", f"127.0.0.1:{self.feed_port}", *extra],
                stdin=sp.DEVNULL, stdout=stream, stderr=sp.STDOUT)
        wait_for(log, r"^ready$", "planckd did not start", self.daemon)
        text = log.read_text()
        self.order_port = int(re.search(r"order entry on 127\.0\.0\.1:(\d+)", text).group(1))
        printed = re.search(r"^identity " + IDENTITY + "$", text, re.M)
        return printed.groups() if printed else None

    def trade(self):
        """Rest an order and leave, which cancels it: two messages on the feed."""
        done = sp.run([self.bin_dir / "planck-client", "--client-id", "1",
                       "--connect", f"127.0.0.1:{self.order_port}"],
                      input=b"sell 1 10 1000\n", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30,
                      check=False)
        text = done.stdout.decode()
        expect(done.returncode == 0 and re.search(r"^accepted client_order_id=1 ", text, re.M),
               "the order was not accepted", text)

    def stop(self):
        if self.daemon is None:
            return
        self.daemon.send_signal(signal.SIGTERM)
        if self.daemon.wait(timeout=30) != 0:
            raise RuntimeError("planckd did not stop cleanly")
        self.daemon = None

    def kill(self):
        if self.daemon is not None and self.daemon.poll() is None:
            self.daemon.kill()
            self.daemon.wait()


class Tap:
    """One planck-mdtap listening where the venue sends."""

    count = 0

    def __init__(self, venue, *options):
        Tap.count += 1
        self.log = venue.work / f"tap{Tap.count}.log"
        with self.log.open("xb") as stream:
            self.process = sp.Popen(
                [venue.bin_dir / "planck-mdtap", "--stream", "0",
                 "--listen", f"127.0.0.1:{venue.feed_port}",
                 "--recovery", f"127.0.0.1:{venue.recovery_port}", *options],
                stdin=sp.DEVNULL, stdout=stream, stderr=sp.STDOUT)
        self.wait_for(r"^listening for stream 0 ", "the tap did not start")

    def wait_for(self, pattern, what):
        return wait_for(self.log, pattern, what, self.process)

    def leave(self):
        """Stop the tap and hand back everything it said."""
        self.process.send_signal(signal.SIGINT)
        if self.process.wait(timeout=30) != 0:
            raise RuntimeError(f"the tap did not leave cleanly:\n{self.log.read_text()}")
        return self.log.read_text()

    def kill(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()


def one_shot(venue, *options):
    """planck-mdtap asking the recovery service once: (exit status, output)."""
    done = sp.run([venue.bin_dir / "planck-mdtap", "--stream", "0",
                   "--recovery", f"127.0.0.1:{venue.recovery_port}", *options],
                  stdin=sp.DEVNULL, stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30, check=False)
    return done.returncode, done.stdout.decode()


def pretend(venue, identity, epoch):
    """A heartbeat on the tap's port, as some other venue would send it."""
    high, low, generation = identity
    datagram = PACKET_HEADER.pack(9000, 0, 0, VERSION, 0, high, low, generation, epoch)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.sendto(datagram, ("127.0.0.1", venue.feed_port))


def expect(condition, what, text=""):
    if not condition:
        raise RuntimeError(f"{what}\n{text}")


def as_numbers(printed):
    high, low, generation, epoch = printed
    return (int(high, 16), int(low, 16), int(generation)), int(epoch)


def managed(venue, taps):
    journal = venue.work / "venue"
    journal.mkdir()
    state = ("--journal", journal, "--durable")

    first = venue.start(*state, "--identity", "create")
    expect(first is not None, "planckd printed no identity line")
    tap = Tap(venue)
    taps.append(tap)
    said = tap.wait_for(r"^following " + IDENTITY + "$", "the tap follows nothing")
    expect(said == first, f"the tap follows {said}, the venue is {first}")
    tap.wait_for(r"^WHOLE: ", "the tap never had its books")

    # The venue starts again. Same history, one generation on, a new epoch.
    venue.stop()
    second = venue.start(*state, "--identity", "resume")
    expect(second[:2] == first[:2] and int(second[2]) == 2 and second[3] != first[3],
           f"resume: {first} became {second}")
    said = tap.wait_for(r"^RESTARTED: the venue started again, " + IDENTITY + r"\. ",
                        "the tap did not notice the venue starting again")
    expect(said == second, f"the tap says the venue is now {said}, it is {second}")
    tap.wait_for(r"^RESTARTED: [^\n]*\n(?:[^\n]*\n)*?WHOLE: ",
                 "the tap did not take its books again after the restart")

    old, old_epoch = as_numbers(first)
    new, new_epoch = as_numbers(second)
    # The venue that was replaced is still sending.
    pretend(venue, old, old_epoch)
    tap.wait_for(r"^planck-mdtap: WARNING: an earlier generation of this history is still "
                 r"sending\. This tap follows generation 2\. [^\n]* Refused: 1$",
                 "the tap did not warn of the venue that was replaced")
    # So is a copy of the new one, another history, and a venue with none.
    # These warnings may wait for the tap to leave: it has just given one.
    pretend(venue, new, new_epoch + 1)
    pretend(venue, (new[0], new[1] ^ 1, 2), new_epoch)
    pretend(venue, (0, 0, 0), new_epoch)
    pretend(venue, old, old_epoch)
    # Time for the tap to read them. What it makes of them is said as it
    # leaves.
    time.sleep(1.0)
    text = tap.leave()

    expect(re.search(r"^planck-mdtap: WARNING: a second venue is sending as generation 2 of "
                     rf"this history under another epoch\. [^\n]* stays with epoch {new_epoch}\. "
                     r"Refused: 1$", text, re.M), "no warning of the twin", text)
    expect(re.search(r"^planck-mdtap: WARNING: a venue that is not the history followed "
                     r"[^\n]* Refused: 2$", text, re.M),
           "no warning of the other history and the venue with none", text)
    expect(len(re.findall(r"WARNING: an earlier generation", text)) == 2 and
           re.search(r"earlier generation [^\n]* Refused: 2$", text, re.M),
           "the second datagram of the old venue went unsaid", text)
    expect(re.search(r"^summary [^\n]* lost=0 [^\n]* venue_restarts=1 other_venues=5$", text,
                     re.M), "the summary does not count one restart and five refusals", text)
    expect("STALE" not in text.split("RESTARTED")[1].split("WHOLE")[1],
           "a venue the tap does not follow made it think it had missed something", text)
    left = re.search(r"^left at --history (\w{16})(\w{16}) --generation (\d+) --epoch (\d+)$",
                     text, re.M)
    expect(left and left.groups() == second, f"left at {left and left.groups()}, not {second}",
           text)
    history = second[0] + second[1]

    # A tap given back what the first one left follows the same start.
    again = Tap(venue, "--history", history, "--generation", second[2], "--epoch", second[3])
    taps.append(again)
    again.wait_for(r"^WHOLE: ", "a tap given the start it left did not follow it")
    # And what that venue publishes is shown.
    venue.trade()
    again.wait_for(r"^1 add symbol=1 sell qty=10 price=1000 ", "the tap did not show an order")
    again.wait_for(r"^2 delete symbol=1 ", "the tap did not show the order being cancelled")
    text = again.leave()
    expect("WARNING" not in text and "RESTARTED" not in text, "the same start was news", text)

    # One that has seen a later generation hears a venue that was replaced.
    ahead = Tap(venue, "--history", history, "--generation", "3")
    taps.append(ahead)
    ahead.wait_for(r"^planck-mdtap: WARNING: an earlier generation of this history is still "
                   r"sending\. This tap follows generation 3\. ",
                   "a tap that had seen generation 3 did not refuse generation 2")
    text = ahead.leave()
    expect("following" not in text and "WHOLE" not in text and "\nsnapshot " not in text,
           "it believed the earlier generation all the same", text)
    expect(re.search(r"^summary messages=0 [^\n]* snapshots=0 ", text, re.M),
           "it took books from the earlier generation", text)

    # One that followed this generation under another epoch meets its twin.
    twin = Tap(venue, "--history", history, "--generation", "2",
               "--epoch", str(new_epoch + 1))
    taps.append(twin)
    twin.wait_for(r"^planck-mdtap: WARNING: a second venue is sending as generation 2 ",
                  "a tap that followed another epoch did not refuse this one")
    expect("following" not in twin.leave(), "it believed the twin all the same")

    # Asking the recovery service once.
    status, text = one_shot(venue, "--snapshot")
    said = re.search(r"^venue " + IDENTITY + "$", text, re.M)
    expect(status == 0 and said and said.groups() == second and "snapshot end" in text,
           "a snapshot did not say which venue made it", text)
    other = f"{int(history, 16) ^ 1:032x}"
    status, text = one_shot(venue, "--snapshot", "--history", other)
    expect(status == 1 and "snapshot stream" not in text and
           re.search(r"^refused: the recovery service answered with " + IDENTITY +
                     r": it is not the history followed$", text, re.M),
           "a snapshot of another history was printed", text)
    status, text = one_shot(venue, "--replay-from", "1")
    said = re.search(r"^venue " + IDENTITY + "$", text, re.M)
    expect(status == 0 and said and said.groups() == second and
           re.search(r"^replay stream=0 first_sequence=1 count=2$", text, re.M) and
           "replay end" in text, "a replay did not say which venue kept it", text)
    status, text = one_shot(venue, "--replay-from", "1", "--history", history,
                            "--generation", "3")
    expect(status == 1 and "replay stream" not in text and " add " not in text and
           re.search(r"^refused: the recovery service answered with " + IDENTITY +
                     r": it is an earlier generation than the one followed", text, re.M),
           "a replay kept by an earlier generation was printed", text)
    venue.stop()


def unmanaged(venue, taps):
    expect(venue.start() is None, "an unmanaged venue printed an identity")
    strict = Tap(venue)
    taps.append(strict)
    strict.wait_for(r"^planck-mdtap: WARNING: a venue with no identity is on this stream and "
                    r"is not listened to\. Give --allow-unmanaged ",
                    "a tap did not say why it hears nothing of an unmanaged venue")
    text = strict.leave()
    expect("following" not in text and "left at" not in text, "it followed it all the same", text)

    status, text = one_shot(venue, "--snapshot")
    expect(status == 1 and "snapshot stream" not in text and
           "refused: the recovery service answered with no identity: it has no identity, and "
           "--allow-unmanaged was not given" in text,
           "a snapshot of an unmanaged venue was printed unasked", text)

    lab = Tap(venue, "--allow-unmanaged")
    taps.append(lab)
    lab.wait_for(r"^following no identity$", "a tap told to allow an unmanaged venue did not")
    lab.wait_for(r"^WHOLE: ", "it never had its books")
    text = lab.leave()
    expect("WARNING" not in text and "left at" not in text,
           "an unmanaged venue has no start to be left at", text)
    status, text = one_shot(venue, "--snapshot", "--allow-unmanaged")
    expect(status == 0 and "snapshot end" in text and "venue " not in text,
           "a snapshot of an unmanaged venue was not printed when allowed", text)
    venue.stop()


def options(venue):
    """What cannot be asked for is refused before anything is listened to."""
    history = "0123456789abcdef0123456789abcdef"
    for bad, word in (
            (("--generation", "3"), "--generation: needs --history"),
            (("--history", history, "--epoch", "5"), "--epoch: needs --generation"),
            (("--history", "abc"), "--history: expected the 32 hexadecimal digits"),
            (("--history", "0" * 32), "--history: expected the 32 hexadecimal digits"),
            (("--history", "-" + history[1:]), "--history: expected the 32 hexadecimal"),
            (("--history", history, "--allow-unmanaged"), "--allow-unmanaged: an unmanaged"),
            (("--history", history, "--generation", "0"), "--generation: expected a number")):
        status, text = one_shot(venue, "--snapshot", *bad)
        expect(status == 2 and word in text, f"{' '.join(bad)} was not refused", text)


def test(bin_dir, work):
    taps = []
    venues = []
    try:
        for part in (managed, unmanaged):
            place = work / part.__name__
            place.mkdir()
            venues.append(Venue(bin_dir, place))
            part(venues[-1], taps)
        options(venues[-1])
    finally:
        for tap in taps:
            tap.kill()
        for venue in venues:
            venue.kill()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        test(Path(sys.argv[1]).resolve(), Path(tmp))
        print("PASS feed following")
