#!/usr/bin/env python3
# SPDX-License-Identifier: CC0-1.0
"""Regression checks for FTPSclientOPTA, run on a PC.

Each check starts a scripted FTPS server of its own (servers/fake_ftps.py, one
fault per check), runs the test driver (src/ftpscli.cpp, built by build.sh)
against it and looks at what the library answered: result, error code,
message, time taken, progress pulses and the longest stretch without one.

    python3 regress.py                 all checks, library build "lib"
    python3 regress.py --tag old       another build (see build.sh, FTPS_LIB_TAG)
    python3 regress.py --only F3,F10   some checks
    python3 regress.py --list          names and what they are about
    python3 regress.py -v              show every run of the driver

Exit code 0 when every check passed. Needs only Python's standard library.
"""
import argparse
import concurrent.futures
import os
import re
import shlex
import socket
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ARGS = None          # set by main()

CHECKS = []          # (name, title, function)

# The longest stretch without a progress pulse that a check accepts. The library pulses every few
# milliseconds while it waits. What it cannot cover is the network stack's own close(): closing a
# connection whose peer does not answer takes up to a second there (TCP_CLOSE_TIMEOUT).
GAP_MS = 2000
_port_lock = threading.Lock()
_next_port = [int(os.environ.get("FTPS_REGRESS_PORT_BASE", "4300"))]


def check(name, title):
    def wrap(fn):
        CHECKS.append((name, title, fn))
        return fn
    return wrap


class Failed(Exception):
    pass


def expect(cond, text):
    if not cond:
        raise Failed(text)


def free_port():
    with _port_lock:
        while True:
            port = _next_port[0]
            _next_port[0] += 1
            s = socket.socket()
            try:
                s.bind((ARGS.bind, port))
                return port
            except OSError:
                continue
            finally:
                s.close()


class Fake:
    """A scripted server with the given scenarios, on a port of its own."""

    def __init__(self, scenarios="", cert="rsa"):
        self.scenarios = scenarios
        self.cert = cert
        self.port = free_port()
        self.log_path = os.path.join(ARGS.logs, "fake-%d.log" % self.port)

    def __enter__(self):
        self.log = open(self.log_path, "w")
        env = dict(os.environ, FTPS_BIND=ARGS.bind)
        self.proc = subprocess.Popen(
            [sys.executable, os.path.join(HERE, "servers", "fake_ftps.py"), str(self.port),
             os.path.join(ARGS.certs, self.cert + ".pem"), self.scenarios],
            stdout=self.log, stderr=subprocess.STDOUT, env=env)
        deadline = time.time() + 10
        while time.time() < deadline:
            s = socket.socket()
            try:
                s.connect((ARGS.bind, self.port))
                s.close()
                # the probe connection is a session of its own: let the server see it end
                time.sleep(0.05)
                return self
            except OSError:
                time.sleep(0.05)
            finally:
                s.close()
        raise Failed("the scripted server did not start (see %s)" % self.log_path)

    def __exit__(self, *exc):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self.log.close()

    def text(self):
        with open(self.log_path) as f:
            return f.read()


LINE = re.compile(
    r"^(?P<cmd>.*?)\s+=> (?P<res>ok|FAIL)\s+err=(?P<err>\S+) nsapi=(?P<nsapi>-?\d+) ms=(?P<ms>\d+) "
    r"pulses=(?P<pulses>\d+) maxgap_ms=(?P<maxgap>\d+) live=(?P<live>\d+) objs=(?P<objs>\d+) "
    r"phase=(?P<phase>\S+)(?P<extra>.*?) msg=\"(?P<msg>.*)\"$")


class Step:
    def __init__(self, m):
        self.cmd = m.group("cmd")
        self.ok = m.group("res") == "ok"
        self.err = m.group("err")
        self.nsapi = int(m.group("nsapi"))
        self.ms = int(m.group("ms"))
        self.pulses = int(m.group("pulses"))
        self.maxgap = int(m.group("maxgap"))
        self.live = int(m.group("live"))
        self.phase = m.group("phase")
        self.msg = m.group("msg")
        self.extra = dict(kv.split("=", 1) for kv in m.group("extra").split() if "=" in kv)

    def __repr__(self):
        return "%s => %s err=%s ms=%d maxgap=%d msg=%r" % (
            self.cmd, "ok" if self.ok else "FAIL", self.err, self.ms, self.maxgap, self.msg)


class Run:
    def __init__(self, out):
        self.out = out
        self.steps = []
        self.end = {}
        for line in out.splitlines():
            m = LINE.match(line)
            if m:
                self.steps.append(Step(m))
            elif line.startswith("end: "):
                self.end = dict(kv.split("=", 1) for kv in line[5:].split())

    def step(self, prefix, nth=0):
        found = [s for s in self.steps if s.cmd.startswith(prefix)]
        expect(len(found) > nth, "no result line for %r in:\n%s" % (prefix, self.out))
        return found[nth]


def pinned_fingerprint():
    with open(os.path.join(ARGS.certs, "rsa.fp")) as f:
        return f.read().strip()


def drive(port, *args, fp=None, pem=None, host=None, sni=None, timeout=150, env=None):
    """One run of the test driver: a list of commands against one server."""
    cmd = [ARGS.driver, "--host", host or ARGS.bind, "--port", str(port), "--user", "ftptest", "--pass", "secret"]
    if pem:
        cmd += ["--pem", os.path.join(ARGS.certs, pem)]
    else:
        cmd += ["--fp", fp or pinned_fingerprint()]
    if sni:
        cmd += ["--sni", sni]
    cmd += [str(a) for a in args]
    full_env = dict(os.environ)
    full_env.update(env or {})
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, env=full_env)
        out = p.stdout.decode("utf-8", "replace")
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b"").decode("utf-8", "replace") + "\n(driver stopped after %d s)" % timeout
    if ARGS.verbose:
        sys.stderr.write("$ %s\n%s\n" % (" ".join(shlex.quote(c) for c in cmd), out))
    return Run(out)


# ---------------------------------------------------------------------------------------------
# What works on the unchanged library too: these guard against a fix breaking something.

@check("basic", "a whole session: folder, upload, size, download, listing, rename, delete")
def _basic():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "mkd", "d1", "store", "d1/a.bin", 5000, "size", "d1/a.bin",
                  "retr", "d1/a.bin", 30000, "list", "d1", 4000, "rename", "d1/a.bin", "d1/b.bin",
                  "dele", "d1/b.bin", "rmd", "d1", "alive", "quit")
        expect(r.end.get("failures") == "0", "a step failed:\n" + r.out)
        expect(r.step("size").extra["bytes"] == "5000", "SIZE did not say 5000")
        expect(r.step("retr").extra["bytesRead"] == "5000", "the download is not 5000 bytes")
        expect(r.step("retr").extra["sum"] == r.step("store").extra["sum"], "the download differs from the upload")
        expect(r.end.get("live") == "0", "a socket was left open: " + str(r.end))


@check("sizes", "uploads and downloads of 0 to 24,576 bytes through a 1,072 byte send buffer")
def _sizes():
    sizes = [0, 1, 535, 536, 537, 1071, 1072, 1073, 2144, 5000, 16384, 16385, 24576]
    with Fake() as f:
        args = ["shim", "sndbuf", 1072, "shim", "rtt_us", 300, "begin", "connect"]
        for n in sizes:
            args += ["store", "s%d.bin" % n, n, "retr", "s%d.bin" % n, 24577]
        r = drive(f.port, *args, "quit")
        for i, n in enumerate(sizes):
            st, re_ = r.step("store", i), r.step("retr", i)
            expect(st.ok, "upload of %d bytes failed: %r" % (n, st))
            expect(re_.ok, "download of %d bytes failed: %r" % (n, re_))
            expect(re_.extra["bytesRead"] == str(n), "download of %d bytes gave %s" % (n, re_.extra["bytesRead"]))
            expect(re_.extra["sum"] == st.extra["sum"], "download of %d bytes differs from the upload" % n)
        expect("OVERRUN" not in r.out, "a download wrote past its buffer")


@check("multiline", "replies of several lines, and a banner of 2,000 bytes")
def _multiline():
    with Fake("multiline,long-banner=2000") as f:
        r = drive(f.port, "begin", "connect", "mkd", "m1", "alive", "quit")
        expect(r.end.get("failures") == "0", "a step failed:\n" + r.out)


@check("reconnect", "reconnect() and reconnecting between uploads")
def _reconnect():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 700, "reconnect", "store", "b.bin", 700,
                  "rbs", 1, "store", "c.bin", 700, "store", "d.bin", 700, "size", "d.bin", "quit")
        expect(r.end.get("failures") == "0", "a step failed:\n" + r.out)
        expect(r.end.get("live") == "0", "a socket was left open: " + str(r.end))


@check("discover", "discoverFingerprint() reads the certificate's fingerprint")
def _discover():
    with Fake() as f:
        r = drive(f.port, "begin", "discover", "connect", "alive", "quit", fp="00" * 32)
        want = pinned_fingerprint()
        expect(r.step("discover").ok and r.step("discover").extra.get("fp") == want, "wrong fingerprint:\n" + r.out)
        expect(r.end.get("failures") == "0", "a step failed after discovery:\n" + r.out)


# ---------------------------------------------------------------------------------------------
# The findings, by their numbers in the pull request that added these tests.

@check("F1", "a data connection that is never answered: bounded, with pulses, session closed")
def _f1():
    with Fake("data-no-accept,data-no-accept-secs=40") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 1000, "alive")
        s = r.step("store")
        expect(not s.ok, "the upload should have failed: %r" % s)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse (the watchdog limit is 30 s)" % s.maxgap)
        # 15 s for the handshake, 5 s for the reply, and a second for each of the two closes
        expect(s.ms < 24000, "the call took %d ms" % s.ms)
        expect(s.err == "ConnectionFailed", "error is %s; the session was closed, so ConnectionFailed" % s.err)
        a = r.step("alive")
        expect(not a.ok and a.ms < 1000, "the session should be closed: %r" % a)


@check("F1b", "a download that stops half way: bounded, with pulses")
def _f1b():
    with Fake("retr-stall=40") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 9000, "retr", "a.bin", 9000)
        s = r.step("retr")
        expect(not s.ok and s.err in ("TransferFailed", "ConnectionFailed"), "expected a failed download: %r" % s)
        expect(s.extra["bytesRead"] == "0", "bytesRead is %s after a failed download" % s.extra["bytesRead"])
        expect(14000 <= s.ms <= 24000, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)


@check("F1c", "a control connection whose TLS handshake is never answered: 15 s, with pulses")
def _f1c():
    with Fake("tls-stall") as f:
        r = drive(f.port, "begin", "connect")
        s = r.step("connect")
        expect(not s.ok and s.err == "ControlTlsHandshakeFailed", "expected ControlTlsHandshakeFailed: %r" % s)
        expect(14000 <= s.ms <= 16500, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)


@check("F3", "the TLS closing message is sent after an upload that fills the send buffer")
def _f3():
    # sizes whose last TLS record leaves less room in a 1,072 byte send buffer than the closing
    # message needs, and sizes on both sides of that band
    sizes = [1000, 1013, 1029, 1036, 1043, 1051, 1072, 2108, 3180, 5000]
    with Fake("strict-eof") as f:
        args = ["shim", "sndbuf", 1072, "shim", "rtt_us", 40000, "begin", "connect"]
        for n in sizes:
            args += ["store", "u%d.bin" % n, n]
        r = drive(f.port, *args, "quit")
        bad = [n for i, n in enumerate(sizes) if not r.step("store", i).ok]
        expect(not bad, "uploads ended without the closing message, sizes %s: %r" % (bad, r.step("store", sizes.index(bad[0])) if bad else ""))
        expect(f.text().count("clean_end=True") == len(sizes), "the server did not see %d clean ends" % len(sizes))


@check("F4", "the reply that ends an upload gets 15 s, not 5")
def _f4():
    with Fake("late226=7") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 3000, "size", "a.bin", "quit")
        s = r.step("store")
        expect(s.ok, "an upload whose reply came after 7 s was reported as failed: %r" % s)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(r.step("size").ok, "the session did not go on: %r" % r.step("size"))


@check("F4b", "an upload that is never confirmed fails after 15 s with pulses")
def _f4b():
    with Fake("no226") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 3000, "alive")
        s = r.step("store")
        expect(not s.ok and s.err == "ConnectionFailed", "expected ConnectionFailed: %r" % s)
        expect(14000 <= s.ms <= 17000, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(not r.step("alive").ok, "the session should be closed")


@check("F5", "a reply that comes late is not taken for the next command's answer")
def _f5():
    # The server answers the upload it could not take after 35 s. By then the call has long
    # returned, and the command after it must not read that answer as its own.
    with Fake("data-no-accept,data-no-accept-secs=35") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 1000, "sleep", 6000, "size", "nofile.bin")
        s = r.step("size")
        expect("425" not in s.msg, "SIZE was answered with the upload's late reply: %r" % s)


@check("F5b", "a reply that ends a failed transfer in time keeps the session, and is shown")
def _f5b():
    with Fake("data-no-accept,data-no-accept-secs=17") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 1000, "size", "nofile.bin", "alive", "quit")
        s = r.step("store")
        expect(not s.ok and s.err == "DataTlsHandshakeFailed", "expected DataTlsHandshakeFailed: %r" % s)
        expect("425" in s.msg, "the server's reply is not in the message: %r" % s)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        z = r.step("size")
        expect(not z.ok and z.err == "SizeQueryFailed" and "550" in z.msg, "SIZE got the wrong answer: %r" % z)
        expect(r.step("alive").ok, "the session should still work: %r" % r.step("alive"))


@check("F6", "a control connection that the server closed is noticed at once")
def _f6():
    with Fake("hangup=2") as f:
        r = drive(f.port, "begin", "connect", "size", "a.bin", "alive")
        expect(r.step("connect").ok, "%r" % r.step("connect"))
        s = r.step("size")
        expect(not s.ok and s.err == "ConnectionFailed", "expected ConnectionFailed: %r" % s)
        expect(s.ms < 1000, "it took %d ms to notice a closed connection" % s.ms)
        expect(not r.step("alive").ok and r.step("alive").ms < 1000, "the session should be closed")
    with Fake("close-after-login") as f:
        r = drive(f.port, "begin", "connect")
        s = r.step("connect")
        expect(not s.ok and s.ms < 2000, "a connection closed during the login: %r" % s)


@check("F6b", "421 from the server ends the session and is reported as such")
def _f6b():
    with Fake("idle421=2") as f:   # the second command after the login: connect() ends with TYPE I
        r = drive(f.port, "begin", "connect", "mkd", "x1", "alive")
        s = r.step("mkd")
        expect(not s.ok and s.err == "ConnectionFailed", "expected ConnectionFailed: %r" % s)
        expect("421" in s.msg, "the 421 text is not in the message: %r" % s)
        a = r.step("alive")
        expect(not a.ok and a.ms < 1000, "the session should be closed at once: %r" % a)


@check("F7", "a reply's time limit holds when half a reply arrives")
def _f7():
    with Fake("half-reply=10") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 100, "size", "a.bin")
        s = r.step("size")
        expect(not s.ok, "expected a failure: %r" % s)
        expect(14000 <= s.ms <= 16500, "the 15 s limit was not kept: %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)


@check("F7b", "a server that never sends its banner: 15 s, with pulses")
def _f7b():
    with Fake("silent-banner") as f:
        r = drive(f.port, "begin", "connect")
        s = r.step("connect")
        expect(not s.ok and s.err == "BannerReadFailed", "expected BannerReadFailed: %r" % s)
        expect(14000 <= s.ms <= 16500, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)


@check("F8", "a handshake that fails is not reported as a certificate failure")
def _f8():
    with Fake("tls13") as f:
        r = drive(f.port, "begin", "connect")
        s = r.step("connect")
        expect(not s.ok and s.err == "ControlTlsHandshakeFailed", "expected ControlTlsHandshakeFailed: %r" % s)


@check("F8b", "a certificate that does not match the pin is reported as a certificate failure")
def _f8b():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", fp="AB" * 32)
        s = r.step("connect")
        expect(not s.ok and s.err == "CertValidationFailed", "expected CertValidationFailed: %r" % s)


@check("F8c", "a certificate that the root CA does not cover is reported as a certificate failure")
def _f8c():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", pem="other.crt", sni="localhost")
        s = r.step("connect")
        expect(not s.ok and s.err == "CertValidationFailed", "expected CertValidationFailed: %r" % s)
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 2000, "retr", "a.bin", 4000, "quit",
                  pem="rsa.crt", sni="localhost")
        expect(r.end.get("failures") == "0", "a session with the right root CA failed:\n" + r.out)


@check("F8d", "a data connection the server drops is a handshake failure, not 'session reuse required'")
def _f8d():
    with Fake("data-reset") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 2000, "alive", "quit")
        s = r.step("store")
        expect(not s.ok and s.err == "DataTlsHandshakeFailed", "expected DataTlsHandshakeFailed: %r" % s)
        expect(r.step("alive").ok, "the session should still work: %r" % r.step("alive"))


@check("F8e", "a server that wants the TLS session reused is reported as SessionReuseRequired")
def _f8e():
    with Fake("reuse-required,seed=seed.bin:3000") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 2000, "retr", "seed.bin", 4000,
                  "list", ".", 2000, "alive", "quit")
        for name in ("store", "retr", "list"):
            s = r.step(name)
            expect(not s.ok and s.err == "SessionReuseRequired", "%s: expected SessionReuseRequired: %r" % (name, s))
        expect(r.step("alive").ok, "the session should still work: %r" % r.step("alive"))


@check("F10", "a download that fills its buffer exactly succeeds; a larger one fails with bytesRead 0")
def _f10():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 3000, "retr", "a.bin", 3000,
                  "retr", "a.bin", 2999, "retr", "a.bin", 3001, "alive", "quit")
        exact, small, large = r.step("retr", 0), r.step("retr", 1), r.step("retr", 2)
        expect(exact.ok and exact.extra["bytesRead"] == "3000", "3,000 bytes into 3,000: %r" % exact)
        expect(exact.extra["sum"] == r.step("store").extra["sum"], "the download differs from the upload")
        expect(not small.ok and small.extra["bytesRead"] == "0", "3,000 bytes into 2,999: %r %s" % (small, small.extra))
        expect(large.ok and large.extra["bytesRead"] == "3000", "3,000 bytes into 3,001: %r" % large)
        expect(r.step("alive").ok, "the session should still work")
        expect("OVERRUN" not in r.out, "a download wrote past its buffer")


@check("F10b", "a listing that fills its buffer exactly succeeds")
def _f10b():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 10, "list", ".", 4000)
        n = int(r.step("list").extra["bytesRead"])
        expect(r.step("list").ok and n > 0, "no listing: %r" % r.step("list"))
        r = drive(f.port, "begin", "connect", "list", ".", n + 1, "list", ".", n, "alive", "quit")
        exact, small = r.step("list", 0), r.step("list", 1)
        expect(exact.ok and exact.extra["bytesRead"] == str(n), "%d bytes into %d: %r" % (n, n + 1, exact))
        expect(not small.ok and small.extra["bytesRead"] == "0", "%d bytes into %d: %r" % (n, n, small))
        expect(r.step("alive").ok, "the session should still work")
        expect("OVERRUN" not in r.out, "a listing wrote past its buffer")


@check("F11", "a download cut short without the TLS closing message is not accepted")
def _f11():
    with Fake("retr-truncate=1500") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 4000, "retr", "a.bin", 8000, "alive", "quit")
        s = r.step("retr")
        expect(not s.ok and s.err == "TransferFailed", "1,500 of 4,000 bytes were accepted: %r %s" % (s, s.extra))
        expect(s.extra["bytesRead"] == "0", "bytesRead is %s" % s.extra["bytesRead"])
        expect(r.step("alive").ok, "the session should still work")


@check("F11b", "a whole download without the TLS closing message is still accepted")
def _f11b():
    with Fake("retr-no-notify") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 4000, "retr", "a.bin", 8000, "alive", "quit")
        s = r.step("retr")
        expect(s.ok and s.extra["bytesRead"] == "4000", "%r %s" % (s, s.extra))
        expect(s.extra["sum"] == r.step("store").extra["sum"], "the download differs from the upload")
        expect(r.step("alive").ok, "the session should still work")


@check("F12", "a connect() that is refused for its arguments leaves the open session as it was")
def _f12():
    with Fake() as f:
        good = pinned_fingerprint()
        r = drive(f.port, "begin", "connect", "fp", "not-a-fingerprint", "connect", "store", "a.bin", 2000,
                  "retr", "a.bin", 2000, "quit", fp=good)
        expect(not r.step("connect", 1).ok, "the second connect() should have been refused")
        expect(r.step("store").ok, "the upload on the first session failed: %r" % r.step("store"))
        expect(r.step("retr").ok, "the download on the first session failed: %r" % r.step("retr"))


@check("F13", "a host name is not taken for an IP address, and an address is not sent as SNI")
def _f13():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "quit", host="localhost", pem="rsa.crt")
        expect(r.step("connect").ok, "a host name with a root CA and no tlsServerName was refused: %r" % r.step("connect"))
        expect("ctrl SNI='localhost'" in f.text(), "the host name was not sent as SNI")
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "quit")
        expect(r.step("connect").ok, "%r" % r.step("connect"))
        expect("ctrl SNI='127.0.0.1'" not in f.text(), "an IP address was sent as SNI")
    with Fake() as f:
        r = drive(f.port, "begin", "connect", pem="rsa.crt")
        s = r.step("connect")
        expect(not s.ok and s.err == "CertValidationFailed" and "tlsServerName" in s.msg,
               "an IP address with a root CA and no tlsServerName was not refused: %r" % s)


@check("F14", "mkd() of a folder that is there succeeds when the server only says 550")
def _f14():
    with Fake("mkd-exists=550_Create_directory_operation_failed.") as f:
        r = drive(f.port, "begin", "connect", "mkd", "k1", "mkd", "k1", "mkd", "k1/k2",
                  "store", "k1/a.bin", 100, "size", "k1/a.bin", "quit")
        expect(r.step("mkd", 0).ok, "first mkd: %r" % r.step("mkd", 0))
        expect(r.step("mkd", 1).ok, "mkd of a folder that is there: %r" % r.step("mkd", 1))
        expect(r.step("mkd", 2).ok, "mkd of a folder in it: %r" % r.step("mkd", 2))
        expect(r.step("size").ok, "the working directory moved: %r" % r.step("size"))


@check("F15", "a path that is too long fails the call and keeps the session")
def _f15():
    with Fake() as f:
        long_path = "d/" + "x" * 200
        r = drive(f.port, "begin", "connect", "size", long_path, "store", long_path, 10, "retr", long_path, 10,
                  "mkd", long_path, "dele", long_path, "rmd", long_path, "rename", "a.bin", long_path,
                  "list", long_path, 100, "alive", "quit")
        for name, err in (("size", "SizeQueryFailed"), ("store", "TransferFailed"), ("retr", "TransferFailed"),
                          ("mkd", "DirectoryCreateFailed"), ("dele", "DeleteFailed"),
                          ("rmd", "DirectoryRemoveFailed"), ("rename", "RenameFailed"), ("list", "ListFailed")):
            s = r.step(name)
            expect(not s.ok and s.err == err, "%s: expected %s: %r" % (name, err, s))
        expect(r.step("alive").ok, "the session was closed over a long path: %r" % r.step("alive"))


@check("F16", "a line break in a path is refused and does not reach the server as a command")
def _f16():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "keep.bin", 100, "size", "a.bin\r\nDELE keep.bin",
                  "size", "keep.bin", "quit")
        expect(not r.step("size", 0).ok, "a path with a line break was accepted")
        expect(r.step("size", 1).ok, "keep.bin is gone: %r" % r.step("size", 1))
        expect("<- DELE" not in f.text(), "the server received a DELE command")


@check("F17", "a PASV reply without brackets is understood")
def _f17():
    with Fake("pasv-noparen") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 2000, "retr", "a.bin", 4000, "quit")
        expect(r.end.get("failures") == "0", "a step failed:\n" + r.out)


@check("F17b", "a PASV reply with seven numbers is refused, not read from its second number")
def _f17b():
    with Fake("pasv-seven") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 2000, "alive", "quit")
        s = r.step("store")
        expect(not s.ok and s.err == "PasvParseFailed", "%r" % s)
        expect(r.step("alive").ok, "the session should still work")


@check("marks", "a second 1xx mark during a transfer is not taken for the reply that ends it")
def _marks():
    with Fake("second-mark") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 3000, "retr", "a.bin", 4000, "list", ".", 2000,
                  "size", "a.bin", "quit")
        expect(r.end.get("failures") == "0", "a step failed:\n" + r.out)
        expect(r.step("size").extra["bytes"] == "3000", "SIZE did not say 3000: its reply was not its own")


@check("F18", "one name lookup per session, not one more per transfer")
def _f18():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 500, "store", "b.bin", 500, "retr", "a.bin", 1000,
                  "list", ".", 2000, "quit", host="localhost")
        expect(r.end.get("failures") == "0", "a step failed:\n" + r.out)
        expect(r.end.get("dns") == "1", "%s name lookups for one session with four transfers" % r.end.get("dns"))


@check("F19", "the reply that ends a download is taken while the data is still coming")
def _f19():
    with Fake("early226") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 6000, "retr", "a.bin", 8000, "alive", "quit")
        s = r.step("retr")
        expect(s.ok and s.extra["sum"] == r.step("store").extra["sum"], "%r" % s)
        expect(r.step("alive").ok, "the session should still work")


@check("abort", "a download the server gives up (426) fails with the server's text and keeps the session")
def _abort():
    with Fake("retr-abort=1500") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 4000, "retr", "a.bin", 8000, "alive", "quit")
        s = r.step("retr")
        expect(not s.ok and "426" in s.msg, "%r" % s)
        expect(s.extra["bytesRead"] == "0", "bytesRead is %s" % s.extra["bytesRead"])
        expect(r.step("alive").ok, "the session should still work: %r" % r.step("alive"))


@check("R7", "reconnect() works with a root CA")
def _r7():
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 800, "reconnect", "retr", "a.bin", 1000, "quit",
                  pem="rsa.crt", sni="localhost")
        expect(r.end.get("failures") == "0", "a step failed:\n" + r.out)


def main():
    global ARGS
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", default=os.environ.get("FTPS_PC_WORK", os.path.join(HERE, "work")),
                    help="the work folder that setup.sh filled (default: FTPS_PC_WORK, or ./work)")
    ap.add_argument("--tag", default=os.environ.get("FTPS_LIB_TAG", "lib"),
                    help="the library build to test: <work>/build/ftpscli-<tag>")
    ap.add_argument("--driver", help="the test driver to run, in place of the one --work and --tag name")
    ap.add_argument("--certs", help="the folder with the test certificates (default: <work>/certs)")
    ap.add_argument("--logs", help="where the scripted servers' logs go (default: <work>/logs)")
    ap.add_argument("--bind", default="127.0.0.1",
                    help="the address the scripted servers listen on and the driver connects to")
    ap.add_argument("--only", default="", help="names of the checks to run, comma separated")
    ap.add_argument("--list", action="store_true", help="list the checks and stop")
    ap.add_argument("-j", "--jobs", type=int, default=4, help="checks run side by side (default 4)")
    ap.add_argument("-v", "--verbose", action="store_true", help="show every run of the driver")
    ARGS = ap.parse_args()
    if ARGS.list:
        for name, title, _ in CHECKS:
            print("%-9s %s" % (name, title))
        return 0
    ARGS.driver = ARGS.driver or os.path.join(ARGS.work, "build", "ftpscli-" + ARGS.tag)
    ARGS.certs = ARGS.certs or os.path.join(ARGS.work, "certs")
    ARGS.logs = ARGS.logs or os.path.join(ARGS.work, "logs")
    if not os.path.exists(ARGS.driver):
        print("no test driver %s: run setup.sh (or build.sh) first" % ARGS.driver)
        return 2
    if not os.path.exists(os.path.join(ARGS.certs, "rsa.pem")):
        print("no test certificates in %s: run setup.sh first" % ARGS.certs)
        return 2
    os.makedirs(ARGS.logs, exist_ok=True)
    only = set(x for x in ARGS.only.split(",") if x)
    todo = [c for c in CHECKS if not only or c[0] in only]

    def one(c):
        name, title, fn = c
        t0 = time.time()
        try:
            fn()
            return name, title, None, time.time() - t0
        except Failed as e:
            return name, title, str(e), time.time() - t0
        except Exception as e:      # a check that broke is a failed check
            return name, title, "%s: %s" % (type(e).__name__, e), time.time() - t0

    results = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, ARGS.jobs)) as pool:
        for name, title, err, secs in pool.map(one, todo):
            results[name] = err
            print("%-9s %-4s %5.1f s  %s" % (name, "ok" if err is None else "FAIL", secs, title), flush=True)
            if err is not None:
                for line in err.splitlines()[:12]:
                    print("            " + line)
    failed = [n for n, e in results.items() if e is not None]
    print("\n%d checks, %d passed, %d failed%s (driver: %s)" % (
        len(results), len(results) - len(failed), len(failed),
        (": " + " ".join(failed)) if failed else "", ARGS.driver))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
