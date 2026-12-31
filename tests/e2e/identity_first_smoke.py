"""Wire version 5, step V3: a start commits its generation before any port opens.

A venue that can be reached is a venue that has said, durably, which start
it is. Otherwise a client, a subscriber or a standby could be told a
generation that a crash a moment later would leave unwritten, and the next
start would use the same number again.

A real planckd with an identity, order entry, feed recovery and
replication, each on a port chosen beforehand. While it starts, this test
tries all three ports without pause. The first time each one answers, the
generation in venue.identity must already be the one this start goes on to
print. That is checked for a first start and for a resume.

Then a start whose generation cannot be committed, because something
stands where the store writes. planckd must exit with status 1, none of
the three ports may ever answer, and the identity on the disk must be as
it was. With the obstacle gone the next start is the next generation, not
the one after: the start that failed took no number.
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

IDENTITY = r"^identity history=(\w{32}) generation=(\d+) epoch=(\d+)$"


def expect(condition, what, text=""):
    if not condition:
        raise RuntimeError(f"{what}\n{text}")


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def on_disk(journal):
    """The generation and epoch in venue.identity, or None if there is none."""
    try:
        record = (journal / "venue.identity").read_bytes()
    except OSError:
        return None
    if len(record) != 64:
        return None
    return struct.unpack_from("<QQ", record, 32)


class Watch(threading.Thread):
    """Tries every port until told to stop. Notes what was on the disk the
    first time each one answered."""

    def __init__(self, ports, journal):
        super().__init__(daemon=True)
        self.ports = ports
        self.journal = journal
        self.seen = {}
        self.done = threading.Event()

    def run(self):
        while not self.done.is_set():
            for name, port in self.ports.items():
                if name in self.seen:
                    continue
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        self.seen[name] = on_disk(self.journal)
                except OSError:
                    pass
            time.sleep(0.0005)

    def finish(self):
        self.done.set()
        self.join(timeout=10)
        return self.seen


def command(bin_dir, journal, ports, mode):
    return [bin_dir / "planckd", "--shards", "1", "--symbols", "1", "--band-ticks", "4096",
            "--orders", "1024", "--huge", "off", "--idle", "sleep", "--feed", "127.0.0.1:9",
            "--retransmit", "127.0.0.1:0", "--listen", f"127.0.0.1:{ports['order entry']}",
            "--recovery", f"127.0.0.1:{ports['feed recovery']}",
            "--replicate", f"127.0.0.1:{ports['replication']}",
            "--journal", journal, "--durable", "--identity", mode]


def start(bin_dir, work, journal, ports, mode, running):
    """Start a venue and stop it again: (the start it printed, what the
    watch saw on the disk when each port first answered)."""
    log = work / f"{len(list(work.glob('*.log'))):02d}-{mode}.log"
    watch = Watch(ports, journal)
    watch.start()
    # Not under stdbuf: a build with AddressSanitizer will not start behind
    # another preloaded library.
    with log.open("xb") as stream:
        child = sp.Popen(command(bin_dir, journal, ports, mode), stdin=sp.DEVNULL,
                         stdout=stream, stderr=sp.STDOUT)
    running.append(child)
    deadline = time.monotonic() + 30
    while not re.search(r"^ready$", log.read_text(), re.M):
        expect(time.monotonic() < deadline and child.poll() is None,
               "planckd did not start", log.read_text())
        time.sleep(0.01)
    deadline = time.monotonic() + 10
    while len(watch.seen) < len(ports):
        expect(time.monotonic() < deadline, f"a port never answered: {watch.seen}",
               log.read_text())
        time.sleep(0.01)
    seen = watch.finish()
    child.send_signal(signal.SIGTERM)
    status = child.wait(timeout=30)
    text = log.read_text()
    expect(status == 0, f"planckd exited with {status}", text)
    printed = re.search(IDENTITY, text, re.M)
    expect(printed is not None, "planckd printed no identity line", text)
    return (int(printed.group(2)), int(printed.group(3))), seen


def expect_committed_first(started, seen, what):
    for name, held in seen.items():
        expect(held == started,
               f"{what}: {name} answered while venue.identity held {held}. "
               f"The start is {started}")


def run(bin_dir, work, running):
    journal = work / "journal"
    journal.mkdir()
    ports = {"order entry": free_port(), "feed recovery": free_port(),
             "replication": free_port()}

    first, seen = start(bin_dir, work, journal, ports, "create", running)
    expect(first[0] == 1, f"a first start is generation {first[0]}")
    expect_committed_first(first, seen, "a first start")

    second, seen = start(bin_dir, work, journal, ports, "resume", running)
    expect(second[0] == 2 and second[1] != first[1], f"a resume gave {second}")
    expect_committed_first(second, seen, "a resume")
    expect(on_disk(journal) == second, "the identity changed as the venue stopped")

    # ---- a start that cannot commit its generation ----
    # The store writes a new identity beside the old one and renames it.
    # A directory of that name cannot be written over.
    obstacle = journal / "venue.identity.tmp"
    obstacle.mkdir()
    (obstacle / "in-the-way").write_bytes(b"x")
    watch = Watch(ports, journal)
    watch.start()
    done = sp.run(command(bin_dir, journal, ports, "resume"), stdin=sp.DEVNULL,
                  stdout=sp.PIPE, stderr=sp.STDOUT, timeout=60, check=False)
    time.sleep(0.2)
    seen = watch.finish()
    text = done.stdout.decode()
    expect(done.returncode == 1, f"a start that could not commit exited with {done.returncode}",
           text)
    expect("identity refused: Io" in text, "planckd did not say why it would not start",
           text)
    expect(not re.search(r"^(ready|order entry on|identity history=)", text, re.M),
           "a start that could not commit its generation went on", text)
    expect(seen == {}, f"a port answered with no generation committed: {seen}", text)
    expect(on_disk(journal) == second, "a start that failed changed the identity", text)

    (obstacle / "in-the-way").unlink()
    obstacle.rmdir()
    third, seen = start(bin_dir, work, journal, ports, "resume", running)
    expect(third[0] == 3, f"the start after one that failed is generation {third[0]}, not 3")
    expect_committed_first(third, seen, "the start after one that failed")


def main():
    bin_dir = Path(sys.argv[1])
    running = []
    with tempfile.TemporaryDirectory(prefix="planck-identity-first-") as scratch:
        try:
            run(bin_dir, Path(scratch), running)
        except Exception as error:  # pylint: disable=broad-except
            print(f"FAIL: {error}")
            return 1
        finally:
            for child in running:
                if child.poll() is None:
                    child.kill()
                    child.wait()
    print("PASS identity first")
    return 0


if __name__ == "__main__":
    sys.exit(main())
