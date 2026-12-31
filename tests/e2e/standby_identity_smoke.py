"""Wire version 5, step V3: a standby keeps the identity of the venue it follows.

A real planckd with an identity and --replicate, and a real planck-standby.
The standby must say which start it follows, in the words planckd used for
itself, and its venue.identity must be the venue's own, byte for byte, as
its journal is. When the venue starts again the standby follows the next
generation and keeps that.

Then the venue is killed and a venue is started on the standby's copy with
--identity resume. It must be the next generation of the same history. A
second standby follows it, through one more restart.

The first venue is then started again on its own directory, which nobody
told that it was replaced. The second standby must refuse it as an
earlier generation than it has followed, and the venue, told so by the
standby, must say that it was replaced and stop by itself. Started once
more its generation equals the one the copy follows: a twin. The standby
must refuse that too, and the venue must warn whoever runs it and stay
up, because nothing says which twin is the rightful one. The standby must
refuse a venue of another history and a venue with no identity, and
change nothing it holds in any of these.

Last, a venue with no identity. A standby follows it only when told to
allow one, keeps no identity for it, and a copy made that way is not given
the identity of a venue that has one. Nor can a venue be started on a copy
that has an identity as if it had none.
"""
import re
import signal
import socket
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path

IDENTITY = r"history=(\w{32}) generation=(\d+) epoch=(\d+)"
ORDER = b"sell 1 10 1000\n"


def expect(condition, what, text=""):
    if not condition:
        raise RuntimeError(f"{what}\n{text}")


def free_port():
    """A TCP port nothing is listening on. --replicate with port 0 means none."""
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def wait_for(log, pattern, what, process, seconds=30):
    deadline = time.monotonic() + seconds
    while True:
        found = re.findall(pattern, log.read_text(), re.M)
        if found:
            return found[-1]
        if time.monotonic() > deadline or process.poll() is not None:
            raise RuntimeError(f"{what}:\n{log.read_text()}")
        time.sleep(0.02)


def until(condition, what, seconds=30):
    deadline = time.monotonic() + seconds
    while not condition():
        expect(time.monotonic() < deadline, what)
        time.sleep(0.02)


class Process:
    """A program left running, with what it prints in a file."""

    count = 0

    def __init__(self, work, name, command):
        Process.count += 1
        self.log = work / f"{Process.count:02d}-{name}.log"
        # Not under stdbuf: it works by LD_PRELOAD, and a build with
        # AddressSanitizer will not start behind another preloaded library.
        with self.log.open("xb") as stream:
            self.child = sp.Popen(command, stdin=sp.DEVNULL, stdout=stream, stderr=sp.STDOUT)

    def wait_for(self, pattern, what):
        return wait_for(self.log, pattern, what, self.child)

    def stop(self):
        self.child.send_signal(signal.SIGTERM)
        status = self.child.wait(timeout=30)
        expect(status == 0, f"{self.log.name} exited with {status}", self.log.read_text())
        return self.log.read_text()

    def kill(self):
        if self.child.poll() is None:
            self.child.kill()
            self.child.wait()


class Venue:
    """One planckd on one journal directory, which a standby may follow."""

    def __init__(self, bin_dir, work, journal, running):
        self.bin_dir = bin_dir
        self.work = work
        self.journal = journal
        self.running = running
        self.replicate = free_port()
        self.process = None
        self.order_port = 0

    def start(self, *extra):
        self.process = Process(
            self.work, "planckd",
            [self.bin_dir / "planckd", "--shards", "1", "--symbols", "1", "--band-ticks", "4096",
             "--orders", "1024", "--huge", "off", "--idle", "sleep", "--listen", "127.0.0.1:0",
             "--retransmit", "127.0.0.1:0", "--feed", "127.0.0.1:9", "--journal", self.journal,
             "--replicate", f"127.0.0.1:{self.replicate}", *extra])
        self.running.append(self.process)
        self.process.wait_for(r"^ready$", "planckd did not start")
        text = self.process.log.read_text()
        self.order_port = int(re.search(r"order entry on 127\.0\.0\.1:(\d+)", text).group(1))
        printed = re.search(r"^identity " + IDENTITY + "$", text, re.M)
        return printed.groups() if printed else None

    def managed(self, mode):
        return self.start("--durable", "--identity", mode)

    def trade(self, *options):
        done = sp.run([self.bin_dir / "planck-client", "--connect",
                       f"127.0.0.1:{self.order_port}", "--client-id", "1", *options],
                      input=ORDER, stdout=sp.PIPE, stderr=sp.STDOUT, timeout=60, check=False)
        text = done.stdout.decode()
        expect(done.returncode == 0 and re.search(r"^accepted client_order_id=", text, re.M),
               "the venue did not take an order", text)

    def stop(self):
        self.process.stop()

    def stopped_itself(self):
        """The venue's exit status and what it printed, once it has gone."""
        status = self.process.child.wait(timeout=30)
        return status, self.process.log.read_text()

    def kill(self):
        self.process.kill()


def standby_command(bin_dir, venue, directory, *options):
    return [bin_dir / "planck-standby", "--primary", f"127.0.0.1:{venue.replicate}",
            "--journal", directory, "--journal-sync", "0", "--stats", "1", *options]


def follow(bin_dir, work, running, venue, directory, *options):
    """A standby left running, once it follows the venue."""
    standby = Process(work, "standby", standby_command(bin_dir, venue, directory, *options))
    running.append(standby)
    standby.wait_for(r"^following from shard=0 ", "the standby did not follow the venue")
    return standby


def refused(bin_dir, venue, directory, *options):
    """Run a standby that must not follow: (exit status, what it printed)."""
    done = sp.run(standby_command(bin_dir, venue, directory, *options), stdin=sp.DEVNULL,
                  stdout=sp.PIPE, stderr=sp.STDOUT, timeout=60, check=False)
    return done.returncode, done.stdout.decode()


def files(directory):
    """What a copy holds: its identity and its journal, by name."""
    if not Path(directory).is_dir():
        return {}
    return {path.name: path.read_bytes() for path in sorted(Path(directory).iterdir())
            if path.name == "venue.identity" or path.name.endswith(".journal")}


def named(start):
    return f"history={start[0]} generation={start[1]} epoch={start[2]}"


def expect_refusal(bin_dir, venue, directory, why, what, *options):
    before = files(directory)
    status, text = refused(bin_dir, venue, directory, *options)
    expect(status == 3 and re.search(rf"^planck-standby: REFUSED: {why}, shard 0$", text, re.M),
           f"{what}: the standby did not refuse with {why} (exit {status})", text)
    expect(files(directory) == before, f"{what}: the standby changed what it holds", text)
    expect("following from" not in text, f"{what}: the standby followed all the same", text)
    return text


def run(bin_dir, work, running):
    first_dir, copy_dir, second_dir = work / "first", work / "copy", work / "second"
    first_dir.mkdir()

    # ---- a venue with an identity, and a standby that keeps it ----
    first = Venue(bin_dir, work, first_dir, running)
    one = first.managed("create")
    expect(one is not None and one[1] == "1", "planckd printed no identity line")
    standby = follow(bin_dir, work, running, first, copy_dir)
    standby.wait_for(rf"^primary {named(one)}$", "the standby did not say which venue it follows")
    expect("this copy follows" not in standby.log.read_text(),
           "a copy that had followed nothing said that it followed something")
    first.trade()
    until(lambda: files(copy_dir) == files(first_dir) and len(files(copy_dir)) == 2,
          "the copy is not the venue's identity and journal, byte for byte")

    # The venue starts again. The standby follows the next generation.
    first.stop()
    two = first.managed("resume")
    expect(two[0] == one[0] and two[1] == "2" and two[2] != one[2], f"a resume gave {two}")
    standby.wait_for(rf"^primary {named(two)}$", "the standby did not follow the next generation")
    first.trade()
    until(lambda: files(copy_dir) == files(first_dir), "the copy fell behind the next generation")
    text = standby.stop()
    expect(re.search(r"^left at shard=0 written=[1-9]", text, re.M),
           "the standby did not say where it stopped", text)

    # It knows what it holds when it comes back.
    standby = follow(bin_dir, work, running, first, copy_dir)
    standby.wait_for(rf"^this copy follows {named(two)}$",
                     "the standby did not say which start its copy follows")
    standby.stop()

    # ---- the venue dies, and a venue is started on the copy ----
    first.kill()
    promoted = Venue(bin_dir, work, copy_dir, running)
    three = promoted.managed("resume")
    expect(three[0] == one[0] and three[1] == "3",
           f"the venue started on the copy is {three}, not generation 3 of {one[0]}")
    promoted.trade()
    second = follow(bin_dir, work, running, promoted, second_dir)
    second.wait_for(rf"^primary {named(three)}$", "the second standby did not say what it follows")
    promoted.stop()
    four = promoted.managed("resume")
    second.wait_for(rf"^primary {named(four)}$", "the second standby did not follow generation 4")
    until(lambda: files(second_dir) == files(copy_dir), "the second copy is not the venue's")
    second.stop()

    # ---- the venue that was replaced comes back, and does not know ----
    back = first.managed("resume")
    expect(back[0] == one[0] and back[1] == "3", f"the first venue came back as {back}")
    text = expect_refusal(bin_dir, first, second_dir, "Stale", "an earlier generation")
    expect("a venue that was replaced" in text, "the standby did not say what Stale means", text)
    # The standby told it so, and that is the venue's own link: it stops.
    status, text = first.stopped_itself()
    expect(status == 1, f"a venue that was replaced exited with {status}", text)
    expect(re.search(r"^planckd: THIS VENUE HAS BEEN REPLACED\. A standby has followed "
                     rf"generation {four[1]} of this history and this venue is generation 3\.",
                     text, re.M),
           "a venue that was replaced did not say so", text)
    expect(re.search(r"^stopping$", text, re.M), "a venue that was replaced did not stop", text)

    # Once more, and its generation is the one the copy follows: a twin.
    twin = first.managed("resume")
    expect(twin[1] == four[1] and twin[2] != four[2], f"no twin: {twin} and {four}")
    text = expect_refusal(bin_dir, first, second_dir, "Twin", "a twin")
    expect("under another epoch" in text, "the standby did not say what Twin means", text)
    # Nothing says which twin is the rightful one. It warns, and stays up.
    first.process.wait_for(rf"^planckd: WARNING: a standby follows generation {four[1]} of this "
                           r"history under another epoch\.",
                           "a venue did not warn of a standby that follows its twin")
    first.trade()
    first.stop()
    expect("HAS BEEN REPLACED" not in first.process.log.read_text(),
           "a venue stopped for a twin as if it had been replaced")

    # ---- another history, and no history ----
    other_dir = work / "other"
    other_dir.mkdir()
    other = Venue(bin_dir, work, other_dir, running)
    expect(other.managed("create")[0] != one[0], "two histories with one name")
    expect_refusal(bin_dir, other, second_dir, "WrongHistory", "another history")
    other.stop()

    plain = Venue(bin_dir, work, work / "plain", running)
    expect(plain.start() is None, "a venue with no identity printed one")
    expect_refusal(bin_dir, plain, second_dir, "WrongHistory", "a venue with no identity")
    expect_refusal(bin_dir, plain, second_dir, "WrongHistory",
                   "a venue with no identity, allowed", "--allow-unmanaged")

    # A standby with nothing follows such a venue only when told to.
    bare_dir = work / "bare"
    text = expect_refusal(bin_dir, plain, bare_dir, "Unmanaged", "no identity and no leave")
    expect("--allow-unmanaged" in text, "the standby did not say how to allow it", text)
    expect(files(bare_dir) == {}, "a standby that refused began a copy")
    bare = follow(bin_dir, work, running, plain, bare_dir, "--allow-unmanaged")
    until(lambda: files(bare_dir) == files(work / "plain"), "the plain copy is not the venue's")
    text = bare.stop()
    expect("primary history" not in text and "venue.identity" not in files(bare_dir),
           "a standby made up an identity for a venue that has none", text)
    plain.stop()

    # A copy made that way is not given the identity of a venue that has one.
    expect_refusal(bin_dir, promoted, bare_dir, "WrongHistory", "files that no history owns")
    expect_refusal(bin_dir, promoted, bare_dir, "WrongHistory",
                   "files that no history owns, allowed", "--allow-unmanaged")
    promoted.stop()

    # And a copy with an identity is not started as a venue with none.
    done = sp.run([bin_dir / "planckd", "--shards", "1", "--symbols", "1", "--huge", "off",
                   "--listen", "127.0.0.1:0", "--feed", "127.0.0.1:9", "--journal", second_dir],
                  stdin=sp.DEVNULL, stdout=sp.PIPE, stderr=sp.STDOUT, timeout=60, check=False)
    expect(done.returncode == 1 and b"identity refused" in done.stdout,
           "a venue with no identity was started on a copy that has one", done.stdout.decode())


def main():
    bin_dir = Path(sys.argv[1])
    running = []
    with tempfile.TemporaryDirectory(prefix="planck-standby-identity-") as scratch:
        try:
            run(bin_dir, Path(scratch), running)
        except Exception as error:  # pylint: disable=broad-except
            print(f"FAIL: {error}")
            return 1
        finally:
            for process in running:
                process.kill()
    print("PASS standby identity")
    return 0


if __name__ == "__main__":
    sys.exit(main())
