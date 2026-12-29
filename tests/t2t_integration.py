#!/usr/bin/env python3
"""End to end on loopback: cpeed_venue publishes a synthetic ITCH day over MoldUDP64 on
two multicast lines with packet loss on both (so some messages are lost on both lines
and must be recovered by re-request), cpeed_t2t rebuilds the books and trades over
OUCH/SoupBinTCP, cpeed_md_reader follows the shared-memory book updates. Run once per
receive mode. Every message must arrive exactly once and in order, every order must be
answered, and the venue must see the same number of orders the client sent."""
import os, re, subprocess, sys, time

venue, client, reader = sys.argv[1:4]
failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print("FAIL", what)


def run(mode, port_base, messages=60000, rate=60000):
    lines = [f"239.100.9.{port_base % 200 + 1}:{port_base}", f"239.100.9.{port_base % 200 + 2}:{port_base + 1}"]
    eps = ["--line-a", lines[0], "--line-b", lines[1], "--rerequest", f"127.0.0.1:{port_base + 2}",
           "--orders", f"127.0.0.1:{port_base + 3}"]
    shm = f"/cpeed_it_{os.getpid()}_{mode}"
    v = subprocess.Popen([venue, "--synthetic", str(messages), "--rate", str(rate), "--loss-a", "0.04",
                          "--loss-b", "0.04", "--linger", "1.5"] + eps, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(0.3)
    r = subprocess.Popen([reader, shm, "--seconds", "30"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    c = subprocess.run([client, "--mode", mode, "--shm", shm, "--interval-us", "300", "--seconds", "60"] + eps,
                       capture_output=True, text=True, timeout=120)
    vout, verr = v.communicate(timeout=60)
    rout, _ = r.communicate(timeout=60)
    out = c.stdout
    print(f"--- {mode}\n{out}{vout}{rout}")
    if "io_uring unavailable" in c.stderr:
        print("  (io_uring unavailable here: skipped)")
        return
    check(c.returncode == 0, f"{mode}: client exit {c.returncode} {c.stderr}")
    m = re.search(r"(\d+) messages delivered in order", out)
    check(m and int(m.group(1)) == messages, f"{mode}: all messages delivered")
    m = re.search(r"re-requests (\d+)", out)
    check(m and int(m.group(1)) > 0, f"{mode}: losses on both lines were re-requested")
    sent = re.search(r"orders: (\d+) sent, (\d+) accepted", out)
    got = re.search(r"venue: (\d+) orders", vout)
    check(sent and got and int(sent.group(1)) > 0 and sent.group(1) == sent.group(2) == got.group(1),
          f"{mode}: orders sent = accepted = received by the venue")
    check("0 without a valid trigger" in vout, f"{mode}: every order carried its trigger")
    check("tick-to-trade" in vout and "tick-to-trade" in out, f"{mode}: tick-to-trade measured")
    check(r.returncode == 0 and re.search(r"md reader: [1-9]\d* top-of-book updates", rout), f"{mode}: shared-memory reader")


for i, mode in enumerate(["spin", "epoll", "uring"]):
    run(mode, 32100 + 10 * i)
print("t2t integration:", "FAILED" if failures else "passed")
sys.exit(1 if failures else 0)
