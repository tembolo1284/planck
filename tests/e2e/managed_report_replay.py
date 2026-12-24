"""Single-shard managed resume with all reports retained, using native clients."""
import re
import signal
import socket
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path


def test(bin_dir, work, death):
    journal = work / "venue"
    journal.mkdir()
    catalog = work / "catalog"
    catalog.write_text("PLANCK-INSTRUMENTS 1\n1 1 BTC-USD BTC USD 0.01 0.00000001 8999000 4096\n")
    options = ["--journal", journal, "--shards", "1", "--orders", "1024", "--symbols", "1",
               "--instruments", catalog]
    children = []

    def launch(name, log, *args):
        with (work/log).open("xb") as stream:
            p = sp.Popen(["stdbuf", "-oL", bin_dir/name, *args],
                         stdin=sp.PIPE, stdout=stream, stderr=sp.STDOUT)
        children.append(p)
        return p

    def wait(proc, log, marker):
        end = time.monotonic()+15
        while time.monotonic() < end:
            text = (work/log).read_text()
            if marker in text:
                return text
            if proc.poll() is not None:
                break
            time.sleep(.01)
        raise RuntimeError(f"missing {marker} in {text}")

    def start(mode):
        proc = launch("planckd", mode, *options, "--identity", mode, "--durable", "--huge", "off",
                      "--listen", "127.0.0.1:0", "--retransmit", "127.0.0.1:0",
                      "--feed", feed, "--retain-reports", "1024", "--idle", "sleep")
        text = wait(proc, mode, "\nready\n")
        endpoint = re.search(r"order entry on (127.0.0.1:\d+)", text)[1]
        fields = re.search(r"identity history=(\w+) generation=(\d+) epoch=(\d+)", text)
        return proc, endpoint, fields.groups()

    def client(cid, label, *args):
        return launch("planck-client", label, "--connect", address, "--client-id", cid, *args)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("127.0.0.1", 0))
        feed = f"127.0.0.1:{sock.getsockname()[1]}"
        server, address, old = start("create")
        buy = client("7", "buyer")
        buy.stdin.write(b"buy 1 10000 9000000 day\n")
        buy.stdin.flush()
        wait(buy, "buyer", "accepted client_order_id=1")
        sell = client("8", "seller")
        sell.stdin.write(b"sell 1 4000 9000000 day\n")
        sell.stdin.flush()
        wait(sell, "seller", "qty=4000 price=9000000 leaves=0")
        wait(buy, "buyer", "qty=4000 price=9000000 leaves=6000")
        server.send_signal(death)
        if server.wait(timeout=10) != (0 if death == signal.SIGTERM else -9):
            raise RuntimeError("unexpected exit")
        for p in (buy, sell):
            p.wait(timeout=5)
        server, address, new = start("resume")
        if old[0] != new[0] or int(new[1]) <= int(old[1]) or old[2] == new[2]:
            raise RuntimeError("bad identity")
        for cid, label in (("7", "buyer"), ("8", "seller")):
            proc = client(cid, label+"2", "--epoch", old[2], "--next-report", "3")
            text = wait(proc, label+"2", "caught up")
            original = re.findall(r"^(?:accepted|executed) .+$", (work/label).read_text(), re.M)
            replay = re.findall(r"^earlier #(\d+): (.+)$", text, re.M)
            if len(original) != 2 or replay[:2] != [("1", original[0]), ("2", original[1])]:
                raise RuntimeError("changed order, match or report")
            if cid == "7":
                order = re.search(r"order_id=(\d+)", original[1])[1]
                expected = f"canceled order_id={order} qty=6000 reason=disconnected "
                if len(replay) != 3 or replay[2][0] != "3" or not replay[2][1].startswith(expected):
                    raise RuntimeError("missing restart cancellation")
            elif len(replay) != 2:
                raise RuntimeError("unexpected seller report")
        server.terminate()
        if server.wait(timeout=10):
            raise RuntimeError("resume failed")
    finally:
        sock.close()
        for p in children:
            if p.poll() is None:
                p.kill()
            p.wait()
            p.stdin.close()


if __name__ == "__main__":
    for sig in (signal.SIGTERM, signal.SIGKILL):
        with tempfile.TemporaryDirectory() as tmp:
            test(Path(sys.argv[1]).resolve(), Path(tmp), sig)
            print("PASS managed report replay", sig.name)
