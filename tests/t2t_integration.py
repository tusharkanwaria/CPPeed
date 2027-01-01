#!/usr/bin/env python3
"""End to end on loopback: cpeed_venue publishes a synthetic ITCH day over MoldUDP64 on
two multicast lines with packet loss on both (so some messages are lost on both lines
and must be recovered by re-request), cpeed_t2t rebuilds the books and trades over
OUCH/SoupBinTCP, cpeed_md_reader follows the shared-memory book updates. Run once per
receive mode. Every message must arrive exactly once and in order, every order must be
answered, and the venue must see the same number of orders the client sent.

Then the venue as an exchange (--exchange: the matching engine generates the feed and
matches the client's orders): once with cpeed_t2t trading against it over lossy lines,
and once with a scripted OUCH client here that rests day orders, cancels them in full
and in part, trades, and sends orders the venue must reject."""
import os, re, socket, struct, subprocess, sys, time

venue, client, reader = sys.argv[1:4]
failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print("FAIL", what)


def endpoints(port_base):
    lines = [f"239.100.9.{port_base % 200 + 1}:{port_base}", f"239.100.9.{port_base % 200 + 2}:{port_base + 1}"]
    return ["--line-a", lines[0], "--line-b", lines[1], "--rerequest", f"127.0.0.1:{port_base + 2}",
            "--orders", f"127.0.0.1:{port_base + 3}"]


def run(mode, port_base, messages=60000, rate=60000, exchange=False):
    eps = endpoints(port_base)
    shm = f"/cpeed_it_{os.getpid()}_{mode}_{port_base}"
    source = ["--exchange", str(messages)] if exchange else ["--synthetic", str(messages)]
    v = subprocess.Popen([venue] + source + ["--rate", str(rate), "--loss-a", "0.04",
                          "--loss-b", "0.04", "--linger", "1.5"] + eps, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(0.3)
    r = subprocess.Popen([reader, shm, "--seconds", "30"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    c = subprocess.run([client, "--mode", mode, "--shm", shm, "--interval-us", "300", "--seconds", "60"] + eps,
                       capture_output=True, text=True, timeout=120)
    vout, verr = v.communicate(timeout=60)
    rout, _ = r.communicate(timeout=60)
    out = c.stdout
    print(f"--- {mode}{' (exchange)' if exchange else ''}\n{out}{vout}{rout}")
    if "io_uring unavailable" in c.stderr:
        print("  (io_uring unavailable here: skipped)")
        return
    check(c.returncode == 0, f"{mode}: client exit {c.returncode} {c.stderr}")
    m = re.search(r"(\d+) messages delivered in order", out)
    if exchange:  # the engine decides how many messages its flow makes
        published = re.search(r"venue: published (\d+) messages", vout)
        check(m and published and m.group(1) == published.group(1), f"{mode}: all messages delivered (exchange)")
        check("match the engine: yes" in vout, f"{mode}: books rebuilt from the feed match the engine")
        ex = re.search(r"(\d+) executions for the client", vout)
        check(ex and int(ex.group(1)) > 0, f"{mode}: the client's orders traded in the engine")
        check(re.search(r"mismatches 0, crossed 0", out), f"{mode}: client books consistent")
    else:
        check(m and int(m.group(1)) == messages, f"{mode}: all messages delivered")
    m = re.search(r"re-requests (\d+)", out)
    check(m and int(m.group(1)) > 0, f"{mode}: losses on both lines were re-requested")
    sent = re.search(r"orders: (\d+) sent, (\d+) accepted, (\d+) rejected", out)
    got = re.search(r"venue: (\d+) orders", vout)
    if exchange:  # orders still in flight when the session closes are rejected (exchange closed)
        closed = re.search(r"(\d+) after the close", vout)
        check(sent and got and closed and int(sent.group(1)) > 0 and sent.group(1) == got.group(1) and
              int(sent.group(1)) == int(sent.group(2)) + int(sent.group(3)) and int(sent.group(3)) == int(closed.group(1)),
              f"{mode}: orders sent = received by the venue = accepted + rejected after the close")
    else:
        check(sent and got and int(sent.group(1)) > 0 and sent.group(1) == sent.group(2) == got.group(1),
              f"{mode}: orders sent = accepted = received by the venue")
    check("0 without a valid trigger" in vout, f"{mode}: every order carried its trigger")
    check("tick-to-trade" in vout and "tick-to-trade" in out, f"{mode}: tick-to-trade measured")
    check(r.returncode == 0 and re.search(r"md reader: [1-9]\d* top-of-book updates", rout), f"{mode}: shared-memory reader")


# ---- a scripted OUCH 4.2 client over SoupBinTCP ------------------------------------

def soup(sock, kind, payload=b""):
    sock.sendall(struct.pack(">H", len(payload) + 1) + kind + payload)


def read_packet(sock, buf):
    while True:
        if len(buf) >= 2:
            n = struct.unpack(">H", buf[:2])[0]
            if len(buf) >= 2 + n:
                pkt = bytes(buf[2:2 + n])
                del buf[:2 + n]
                return pkt[:1], pkt[1:]
        chunk = sock.recv(65536)
        if not chunk:
            raise EOFError("venue closed the connection")
        buf += chunk


def enter(token, side, shares, stock, price, tif):
    return (b"O" + token.ljust(14).encode() + side.encode() + struct.pack(">I", shares) + stock.ljust(8).encode() +
            struct.pack(">II", price, tif) + b"    " + b"YPN" + struct.pack(">I", 0) + b"N ")


def cancel(token, leave):
    return b"X" + token.ljust(14).encode() + struct.pack(">I", leave)


def scripted_client(port_base):
    """Day orders rest and are cancelled (in full and in part), a marketable day order
    trades, and bad orders are rejected; every reply is checked."""
    eps = endpoints(port_base)
    # a session long enough (about 3 s) that every step below happens while it is open
    v = subprocess.Popen([venue, "--exchange", "300000", "--rate", "100000", "--linger", "0.5"] + eps,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(0.3)
    s = socket.create_connection(("127.0.0.1", port_base + 3), timeout=10)
    buf = bytearray()
    soup(s, b"L", b"TEST  " + b" " * 10 + b" " * 10 + b"1".rjust(20))
    kind, _ = read_packet(s, buf)
    check(kind == b"A", "scripted: login accepted")
    replies = {}

    def expect(token, count):  # sequenced replies for this token, skipping heartbeats
        got = replies.setdefault(token, [])
        while len(got) < count:
            kind, payload = read_packet(s, buf)
            if kind != b"S":
                continue
            t = payload[9:23].decode().strip()
            replies.setdefault(t, []).append(payload)
        return got

    day = 99998
    soup(s, b"U", enter("D1", "B", 100, "X0", 105_000, day))   # $10.50: far below the market, rests
    r = expect("D1", 1)
    check(r[0][:1] == b"A", "scripted: day order accepted")
    soup(s, b"U", enter("D2", "S", 100, "X1", 100_000, day))   # $10.00 sell: marketable, trades at the bids
    r = expect("D2", 2)
    check(r[0][:1] == b"A" and r[1][:1] == b"E", "scripted: marketable order executed")
    shares, price = struct.unpack(">II", r[1][23:31])
    check(r[1][31:32] == b"R" and price > 100_000, f"scripted: took liquidity at a better price ({price})")
    done = shares
    while done < 100:  # the rest of it, at the next bids
        r = expect("D2", len(r) + 1)
        done += struct.unpack(">I", r[-1][23:27])[0]
    soup(s, b"U", cancel("D1", 0))
    r = expect("D1", 2)
    check(r[1][:1] == b"C" and struct.unpack(">I", r[1][23:27])[0] == 100 and r[1][27:28] == b"U",
          "scripted: cancel in full")
    soup(s, b"U", enter("D3", "B", 500, "X2", 105_000, day))
    expect("D3", 1)
    soup(s, b"U", cancel("D3", 200))                           # leave 200 open
    r = expect("D3", 2)
    check(r[1][:1] == b"C" and struct.unpack(">I", r[1][23:27])[0] == 300, "scripted: partial cancel leaves 200")
    soup(s, b"U", enter("D4", "B", 100, "X0", 105_001, day))   # off the cent grid
    r = expect("D4", 1)
    check(r[0][:1] == b"J" and r[0][23:24] == b"X", "scripted: price off the tick rejected")
    soup(s, b"U", enter("D5", "B", 100, "NOPE", 105_000, day))
    r = expect("D5", 1)
    check(r[0][:1] == b"J" and r[0][23:24] == b"S", "scripted: unknown stock rejected")
    soup(s, b"O")
    s.close()
    vout, verr = v.communicate(timeout=60)
    print(f"--- scripted OUCH client (exchange)\n{vout}")
    check(v.returncode == 0, f"scripted: venue exit {v.returncode} {verr}")
    check(re.search(r"client orders: 2 rested, 2 cancelled, 0 after the close", vout), "scripted: venue counted the client's orders")
    check("match the engine: yes" in vout, "scripted: books rebuilt from the feed match the engine")


for i, mode in enumerate(["spin", "epoll", "uring"]):
    run(mode, 32100 + 10 * i)
run("spin", 32140, exchange=True)
scripted_client(32150)
print("t2t integration:", "FAILED" if failures else "passed")
sys.exit(1 if failures else 0)
