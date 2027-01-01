#!/usr/bin/env python3
"""Local loopback only. Exercise negotiation, stable leases, slow readers,
credit waits, EOF and shutdown. Optional --bench reports actual TCP RTT and
burst throughput (client-driven, not a wire-capacity or scheduler benchmark)."""
import argparse
import concurrent.futures
import re
import resource
import signal
import socket
import statistics
import subprocess
import threading
import time
import zlib

IAC, SB, SE, WILL, WONT, DO, DONT = 255, 250, 240, 251, 252, 253, 254
TTYPE, NAWS, CHARSET, GMCP, MCCP2 = 24, 31, 42, 201, 86


def frame(option, body):
    return bytes((IAC, SB, option)) + body.replace(b"\xff", b"\xff\xff") + bytes((IAC, SE))


class Client:
    def __init__(self, port, mccp=False, features=True, rcvbuf=0):
        self.sock = socket.socket()
        self.sock.settimeout(10)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        if rcvbuf:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.sock.connect(("127.0.0.1", port))
        self.mccp, self.features = mccp, features
        self.pending = bytearray()
        self.state, self.cmd, self.option = "data", 0, 0
        self.sb = bytearray()
        self.ttype = 0
        self.inflater = None
        self.compressed = False
        self.finished = False

    def send(self, data):
        self.sock.sendall(data.replace(b"\xff", b"\xff\xff"))

    def negotiation(self, cmd, opt):
        accept = self.features and opt in (TTYPE, NAWS, CHARSET, GMCP)
        accept |= self.mccp and opt == MCCP2
        if cmd == DO:
            self.sock.sendall(bytes((IAC, WILL if accept else WONT, opt)))
            if accept and opt == NAWS:
                self.sock.sendall(frame(NAWS, b"\x00\x50\x00\x18"))
        elif cmd == WILL:
            self.sock.sendall(bytes((IAC, DO if accept else DONT, opt)))
            if accept and opt == GMCP:
                self.sock.sendall(frame(GMCP, b'Core.Hello {"client":"Mudlet","version":"4.17"}'))

    def subneg(self):
        body = bytes(self.sb)
        if self.option == TTYPE and body == b"\x01":
            reply = (b"MUDLET 4.17", b"XTERM", b"MTTS 269")[min(self.ttype, 2)]
            self.ttype += 1
            self.sock.sendall(frame(TTYPE, b"\x00" + reply))
        elif self.option == CHARSET and body[:1] == b"\x01":
            self.sock.sendall(frame(CHARSET, b"\x02UTF-8"))
        elif self.option == MCCP2 and not body and self.mccp:
            assert self.inflater is None
            self.compressed = True
            self.inflater = zlib.decompressobj()
            return True
        return False

    def parse(self, data):
        i = 0
        while i < len(data):
            if self.state == "data":
                end = data.find(b"\xff", i)
                if end == -1:
                    self.pending.extend(data[i:])
                    return len(data)
                self.pending.extend(data[i:end])
                i = end + 1
                self.state = "iac"
                continue
            b = data[i]
            i += 1
            if self.state == "iac":
                if b == IAC:
                    self.pending.append(b)
                    self.state = "data"
                elif b in (WILL, WONT, DO, DONT):
                    self.cmd, self.state = b, "cmd"
                elif b == SB:
                    self.state = "sb_opt"
                else:
                    self.state = "data"
            elif self.state == "cmd":
                self.state = "data"
                self.negotiation(self.cmd, b)
            elif self.state == "sb_opt":
                self.option, self.state = b, "sb"
                self.sb.clear()
            elif self.state == "sb":
                if b == IAC:
                    self.state = "sb_iac"
                else:
                    self.sb.append(b)
            elif self.state == "sb_iac":
                if b == IAC:
                    self.sb.append(b)
                    self.state = "sb"
                elif b == SE:
                    self.state = "data"
                    if self.subneg():
                        return i
                else:
                    raise AssertionError("invalid SB framing")
        return i

    def recv(self):
        data = self.sock.recv(65536)
        if not data:
            return False
        while data:
            if self.inflater is None:
                used = self.parse(data)
                data = data[used:]
            else:
                out = self.inflater.decompress(data)
                assert self.parse(out) == len(out)
                data = self.inflater.unused_data
                if self.inflater.eof:
                    self.finished = True
                    self.inflater = None
                else:
                    assert not data
                    break
        return True

    def read(self, length):
        while len(self.pending) < length:
            assert self.recv(), "unexpected EOF"
        result = bytes(self.pending[:length])
        del self.pending[:length]
        return result

    def greeting(self):
        start = time.monotonic_ns()
        while b"\n" not in self.pending:
            assert self.recv(), "EOF during greeting"
        n = self.pending.index(b"\n") + 1
        banner = self.read(n)
        assert b"Telnetty ready" in banner, banner
        assert (b"\x1b[38;2;" in banner) == self.features, banner
        if self.features:
            assert self.ttype == 3
        if self.mccp:
            assert self.compressed, "MCCP start before banner"
        return (time.monotonic_ns() - start) / 1e6

    def close_clean(self):
        self.sock.shutdown(socket.SHUT_WR)
        while self.recv():
            pass
        assert not self.pending, "extra echo"
        if self.mccp:
            assert self.finished, "missing zlib trailer"
        self.sock.close()

    def close(self):
        self.sock.close()


class Server:
    def __init__(self, exe, batch, mccp, sndbuf=4096, stall=3000, record=0):
        self.proc = subprocess.Popen(
            [exe, "0", str(batch), str(int(mccp)), str(sndbuf), str(stall), str(record)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        self.lines = []
        self.started = threading.Event()
        self.reader = threading.Thread(target=self.collect, daemon=True)
        self.reader.start()
        if not self.started.wait(10) or not self.lines:
            self.stop()
            raise RuntimeError("server did not start")
        match = re.search(r"listening 127\.0\.0\.1:(\d+)", self.lines[0])
        if not match:
            self.stop()
            raise RuntimeError("server listener failed")
        self.port = int(match[1])

    def collect(self):
        for line in self.proc.stdout:
            self.lines.append(line.strip())
            self.started.set()
        self.started.set()

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise AssertionError("server failed to join coroutines on shutdown")
        finally:
            self.reader.join(timeout=2)
        error = self.proc.stderr.read()
        assert self.proc.returncode == 0, (self.proc.returncode, error, self.lines)
        assert not error, error
        return [
            {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
            for line in self.lines if line.startswith("session ")
        ]


def check_stats(stats):
    for s in stats:
        assert s["peak_wire"] <= 16384 and s["peak_logical"] <= 32768, s


def smoke(exe, modes):
    for mccp in modes:
        server = Server(exe, 16, mccp)
        try:
            for features in (False, True):
                c = Client(server.port, mccp, features)
                try:
                    c.greeting()
                    payload = b"one\xfftwo\r\n"
                    for b in payload.replace(b"\xff", b"\xff\xff"):
                        c.sock.sendall(bytes((b,)))
                    assert c.read(len(payload)) == payload
                    c.close_clean()
                finally:
                    c.close()
            # No reply at all: fallback must not wait forever.
            if not mccp:
                with socket.create_connection(("127.0.0.1", server.port), timeout=3) as c:
                    start = time.monotonic()
                    out = b""
                    while b"Telnetty ready\r\n" not in out:
                        chunk = c.recv(4096)
                        assert chunk
                        out += chunk
                    assert 0.4 <= time.monotonic() - start < 2
                    c.shutdown(socket.SHUT_WR)
                    while c.recv(4096):
                        pass
        finally:
            stats = server.stop()
            check_stats(stats)
        assert len(stats) == (2 if mccp else 3) and all(s["clean"] for s in stats), stats
    print("plain"+("/MCCP2" if True in modes else "")+", fragmented IAC, negotiated truecolor/UTF-8, silent fallback, clean EOF: PASS")


def slow_reader(exe):
    server = Server(exe, 16, False, sndbuf=4096, stall=3000)
    c = Client(server.port, rcvbuf=16384)
    interactive = None
    try:
        c.greeting()
        payload = b"0123456789abcdef" * 65536
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            pending = pool.submit(c.send, payload)
            time.sleep(0.25)
            # Interactive client must finish while the slow one still isn't reading.
            interactive = Client(server.port)
            interactive.greeting()
            start = time.monotonic()
            interactive.send(b"ping!")
            assert interactive.read(5) == b"ping!"
            latency = (time.monotonic()-start)*1000
            interactive.close_clean()
            assert c.read(len(payload)) == payload
            pending.result(timeout=10)
        c.close_clean()
    finally:
        c.close()
        if interactive:
            interactive.close()
        stats = server.stop()
        check_stats(stats)
    assert len(stats) == 2 and all(s["clean"] for s in stats), stats
    bulk = max(stats, key=lambda s:s["input"])
    assert bulk["input"] == len(payload) and bulk["credit_waits"] > 0, stats
    print(f"slow reader + interactive: PASS, credit_waits={bulk['credit_waits']}, "
          f"peak wire={bulk['peak_wire']}, peak logical={bulk['peak_logical']}, "
          f"short writes={bulk['short']}, ping={latency:.3f} ms")


def shutdown(exe):
    server = Server(exe, 16, False, sndbuf=4096, stall=500)
    c = Client(server.port, rcvbuf=4096)
    try:
        c.greeting()
        # Send enough to fill both bounded queues, never consume the echo.
        c.sock.setblocking(False)
        until = time.monotonic()+0.2
        chunk = b"x"*65536
        while time.monotonic()<until:
            try:
                c.sock.send(chunk)
            except BlockingIOError:
                break
        # Stay idle beyond output progress deadline; the writer must cancel
        # its wait and retire, not re-submit an uncertain write.
        time.sleep(0.8)
        stats = server.stop()
        check_stats(stats)
        assert len(stats)==1 and not stats[0]["clean"] and stats[0]["stalls"]>=1, stats
    finally:
        c.close()
        if server.proc.poll() is None:
            server.stop()
    print("stalled writer timeout + joined shutdown: PASS")


def cancel_active(exe):
    server = Server(exe, 16, False, sndbuf=4096, stall=5000)
    bulk = Client(server.port, rcvbuf=4096)
    idle = None
    try:
        bulk.greeting()
        idle = Client(server.port)
        idle.greeting()
        bulk.sock.setblocking(False)
        chunk = b"x"*65536
        until = time.monotonic()+0.25
        while time.monotonic()<until:
            try:
                bulk.sock.send(chunk)
            except BlockingIOError:
                time.sleep(0.005)
        start = time.monotonic()
        stats = server.stop()
        elapsed = time.monotonic()-start
        check_stats(stats)
        assert len(stats)==2 and not any(s["clean"] for s in stats), stats
        assert any(s["credit_waits"]>0 for s in stats), stats
        assert not any(s["stalls"] for s in stats) and elapsed<4, stats
    finally:
        bulk.close()
        if idle:
            idle.close()
        if server.proc.poll() is None:
            server.stop()
    print(f"active reader/writer cancellation: PASS, shutdown={elapsed*1000:.1f} ms")


def percentile(values, p):
    return sorted(values)[min(len(values)-1, int(p*len(values)))]


def bench(exe, modes):
    for mode in modes:
        for burst in (1, 16):
            for batch in (1, 16):
                cpu_before=resource.getrusage(resource.RUSAGE_CHILDREN)
                server = Server(exe,batch,mode,sndbuf=0,record=64)
                times = []
                try:
                    c=Client(server.port,mode)
                    ready=c.greeting()
                    packet = b"space eagle soars; " * 3 + b"......."
                    assert len(packet)==64
                    # Identical offered load: one send per burst, read echo.
                    data=packet*burst
                    for i in range(128):
                        c.send(data); assert c.read(len(data))==data
                    start=time.monotonic_ns()
                    for i in range(2048):
                        before=time.monotonic_ns()
                        c.send(data); assert c.read(len(data))==data
                        times.append((time.monotonic_ns()-before)/1000)
                    elapsed=(time.monotonic_ns()-start)/1e9
                    c.close_clean()
                finally:
                    stats=server.stop()
                check_stats(stats)
                assert len(stats)==1 and stats[0]["clean"], stats
                s=stats[0]
                cpu_after=resource.getrusage(resource.RUSAGE_CHILDREN)
                cpu_ms=(cpu_after.ru_utime+cpu_after.ru_stime-cpu_before.ru_utime-cpu_before.ru_stime)*1000
                print(f"mccp={int(mode)} burst={burst} group={batch} ready={ready:.2f} ms "
                      f"p50={statistics.median(times):.2f} us p99={percentile(times,.99):.2f} us "
                      f"MiB/s={len(data)*2048/elapsed/1048576:.2f} "
                      f"records={s['records']} writes={s['writes']} wire={s['wire']} input={s['input']} "
                      f"server_cpu_ms={cpu_ms:.2f} "
                      f"wait_calls={s['writer_parks']} credit={s['credit_waits']}")


if __name__=="__main__":
    ap=argparse.ArgumentParser()
    ap.add_argument("exe")
    ap.add_argument("--bench",action="store_true")
    ap.add_argument("--no-zlib",action="store_true")
    args=ap.parse_args()
    modes=(False,) if args.no_zlib else (False,True)
    smoke(args.exe,modes)
    slow_reader(args.exe)
    shutdown(args.exe)
    cancel_active(args.exe)
    if args.bench:
        bench(args.exe,modes)
