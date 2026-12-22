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

A check fails as well when one of its own tools went wrong, whatever the driver
had printed by then: the driver did not end in time, or ended in another way
than by returning 0 or 1 (a crash, a command it does not know), or the scripted
server ended by itself. Otherwise a run that hangs or crashes after its last
result line would pass every check that only reads the lines before it.

Two rules hold for every failed step of every check (run_check): the check
asked for the step, and the step's error code fits the session it left behind,
as the library's README promises it (out_of_keeping). The second one also
holds every quit to leaving no socket open.
"""
import argparse
import concurrent.futures
import os
import re
import shlex
import shutil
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
        # results are kept by name: a name used twice would show one result for two checks
        assert name not in [c[0] for c in CHECKS], "two checks are called %s" % name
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

    def __exit__(self, exc_type, exc, tb):
        # The server runs until it is stopped here. One that is gone already broke on the way
        # (it ends itself when its script fails), and a connection it dropped for that reason
        # looks to the driver like a fault of the kind many checks ask for.
        ended = self.proc.poll()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self.log.close()
        if ended is None:
            return False
        gone = "the scripted server ended by itself with exit code %s (see %s)" % (ended, self.log_path)
        if exc_type is None:
            raise Failed(gone)
        if exc_type is Failed:
            raise Failed("%s\n%s" % (exc, gone))
        return False

    def text(self):
        with open(self.log_path) as f:
            return f.read()


LINE = re.compile(
    r"^(?P<cmd>.*?)\s+=> (?P<res>ok|FAIL)\s+err=(?P<err>\S+) dead=(?P<dead>[01]) nsapi=(?P<nsapi>-?\d+) ms=(?P<ms>\d+) "
    r"pulses=(?P<pulses>\d+) maxgap_ms=(?P<maxgap>\d+) live=(?P<live>\d+) objs=(?P<objs>\d+) "
    r"phase=(?P<phase>\S+)(?P<extra>.*?) msg=\"(?P<msg>.*)\"$")


class Step:
    def __init__(self, m):
        self.cmd = m.group("cmd")
        self.ok = m.group("res") == "ok"
        self.err = m.group("err")
        self.dead = m.group("dead") == "1"     # what ftpsIsSessionDead() makes of the code
        self.nsapi = int(m.group("nsapi"))
        self.ms = int(m.group("ms"))
        self.pulses = int(m.group("pulses"))
        self.maxgap = int(m.group("maxgap"))
        self.live = int(m.group("live"))
        self.phase = m.group("phase")
        self.msg = m.group("msg")
        self.extra = dict(kv.split("=", 1) for kv in m.group("extra").split() if "=" in kv)
        self.seen = False       # a check asked for this step (Run.step)
        self.kept = False       # ... and said that it leaves the open session open (session_kept)

    def __repr__(self):
        return "%s => %s err=%s dead=%d live=%d ms=%d maxgap=%d msg=%r" % (
            self.cmd, "ok" if self.ok else "FAIL", self.err, self.dead, self.live, self.ms, self.maxgap,
            self.msg)


# The driver runs of the check that a thread is on (checks run side by side, one to a thread).
_mine = threading.local()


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
        if getattr(_mine, "runs", None) is not None:
            _mine.runs.append(self)

    def step(self, prefix, nth=0, session_kept=False):
        """The nth step whose command begins with prefix.

        session_kept=True is for a call that the check expects to be refused for its arguments
        while a session is open: its code says "closed" and the session stays (out_of_keeping).
        """
        found = [s for s in self.steps if s.cmd.startswith(prefix)]
        expect(len(found) > nth, "no result line for %r in:\n%s" % (prefix, self.out))
        found[nth].seen = True
        if session_kept:
            expect(not found[nth].ok and found[nth].dead,
                   "expected a refusal with a code that ftpsIsSessionDead() takes for a closed session: %r"
                   % found[nth])
            found[nth].kept = True
        return found[nth]


def overlooked(runs):
    """The steps that failed and that the check did not ask for, each with its run."""
    return [(s, r) for r in runs for s in r.steps if not s.ok and not s.seen]


def out_of_keeping(runs):
    """The steps whose error code does not fit the sockets they left open: (step, run, sockets).

    What the code of a failed call tells of the session is a promise of the library's README
    ("What a failed call leaves behind"), and a sketch decides by it whether to go on with the
    session. The driver prints both sides for every step: dead= is what ftpsIsSessionDead()
    makes of the code, live= the number of sockets that are open after the step.
    For a step that failed:
      - A code for which the helper answers false: the session is open and the data connection
        is closed, so one socket is open.
      - A code for which it answers true: the library closed the session, or there was none, so
        no socket is open. The README's exception is a call that is refused for its arguments
        while a session is open: that session stays. A check that expects such a refusal asks
        for the step with session_kept=True.
    And for quit(), whether the step failed or not: no socket is open after it, whatever the
    code (QuitFailed is one for which the helper answers false).
    """
    wrong = []
    for run in runs:
        for s in run.steps:
            if s.cmd.split()[:1] == ["quit"]:
                sockets = 0
            elif s.ok:
                continue
            elif s.dead and not s.kept:
                sockets = 0
            else:
                sockets = 1
            if s.live != sockets:
                wrong.append((s, run, sockets))
    return wrong


def run_check(fn):
    """Runs one check. Failed tells why it did not pass.

    A check that expects a step to fail asks for that step to see how it failed, and one that
    expects none to fail reads the count in the driver's last line. So a failed step that the
    check did not ask for is one it did not reckon with, and the check fails for it: a failure
    that nobody looks at would otherwise pass.

    Every failed step is also held to what its error code says of the session (out_of_keeping).
    """
    outer = getattr(_mine, "runs", None)
    _mine.runs = []
    try:
        fn()
        missed = overlooked(_mine.runs)
        if missed:
            step, run = missed[0]
            raise Failed("%d failed step%s that the check did not look at. The first: %r\nin:\n%s" % (
                len(missed), "" if len(missed) == 1 else "s", step, run.out))
        wrong = out_of_keeping(_mine.runs)
        if wrong:
            step, run, sockets = wrong[0]
            raise Failed("the error code of a step does not fit the session it left behind: "
                         "%d socket%s open where the step and its code stand for %d (README, \"What a "
                         "failed call leaves behind\"): %r\nin:\n%s" % (
                             step.live, " is" if step.live == 1 else "s are", sockets, step, run.out))
    finally:
        _mine.runs = outer


def pinned_fingerprint():
    with open(os.path.join(ARGS.certs, "rsa.fp")) as f:
        return f.read().strip()


def drive(port, *args, fp=None, pem=None, host=None, sni=None, timeout=150, env=None, program=None):
    """One run of the test driver: a list of commands against one server."""
    cmd = list(program or [ARGS.driver])
    cmd += ["--host", host or ARGS.bind, "--port", str(port), "--user", "ftptest", "--pass", "secret"]
    if pem:
        cmd += ["--pem", os.path.join(ARGS.certs, pem)]
    else:
        cmd += ["--fp", fp or pinned_fingerprint()]
    if sni:
        cmd += ["--sni", sni]
    cmd += [str(a) for a in args]
    full_env = dict(os.environ)
    full_env.update(env or {})
    shown = " ".join(shlex.quote(c) for c in cmd)
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, env=full_env)
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b"").decode("utf-8", "replace")
        if ARGS.verbose:
            sys.stderr.write("$ %s\n%s\n(stopped after %d s)\n" % (shown, out, timeout))
        raise Failed("the driver did not end within %d s and was stopped. Its output until then:\n%s" % (timeout, out))
    out = p.stdout.decode("utf-8", "replace")
    if ARGS.verbose:
        sys.stderr.write("$ %s\n%s(exit code %d)\n" % (shown, out, p.returncode))
    # The driver returns 0 when every command worked and 1 when one failed, which is what many
    # checks ask for. Anything else is the driver itself going wrong: a crash (a negative number
    # here), or 2 for a command or a knob it does not know.
    if p.returncode not in (0, 1):
        raise Failed("the driver ended abnormally (exit code %d). Its output:\n%s" % (p.returncode, out))
    run = Run(out)
    # Its last line counts the failed commands, and the exit code is made from that count.
    failures = run.end.get("failures")
    expect(failures is not None and (failures == "0") == (p.returncode == 0),
           "the driver's exit code %d does not fit its last line:\n%s" % (p.returncode, out))
    return run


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
        expect("ctrl SNI='127.0.0.1'" not in f.text(), "an IP address was sent as SNI")
    with Fake() as f:
        r = drive(f.port, "begin", "discover", host="localhost", fp="00" * 32)
        expect(r.step("discover").ok, "%r" % r.step("discover"))
        expect("ctrl SNI='localhost'" in f.text(), "the host name was not sent as SNI")
    # It ends a session that is open, also when it succeeds (README): the command after it finds
    # none, and a new connect() works.
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "discover", "alive", "connect", "alive", "quit")
        d = r.step("discover")
        expect(d.ok and d.live == 0, "discoverFingerprint() should have ended the open session: %r" % d)
        a = r.step("alive")
        expect(not a.ok and a.err == "ConnectionFailed", "the command after it should find no session: %r" % a)
        expect(r.step("alive", 1).ok, "the session of a new connect() should work: %r" % r.step("alive", 1))
        expect(r.step("quit").ok, "%r" % r.step("quit"))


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
        # What keeps the late reply from the next command: the upload waits 5 s for the reply
        # that it is owed and then closes the session, and nothing is sent on a closed session.
        u = r.step("store")
        expect(not u.ok and u.err == "ConnectionFailed", "the upload should end with the session closed: %r" % u)
        expect(u.maxgap < GAP_MS, "%d ms without a progress pulse" % u.maxgap)
        expect(not s.ok and s.err == "ConnectionFailed", "SIZE should find the session closed: %r" % s)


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


@check("F12", "a call that is refused for its arguments leaves the open session as it was")
def _f12():
    with Fake() as f:
        good = pinned_fingerprint()
        r = drive(f.port, "begin", "connect", "fp", "not-a-fingerprint", "connect", "store", "a.bin", 2000,
                  "retr", "a.bin", 2000, "quit", fp=good)
        # The refusal comes with a code that otherwise stands for a closed session, so
        # ftpsIsSessionDead() answers true for it, and the session it left alone is open all the
        # same: the README's one exception (session_kept, see out_of_keeping).
        s = r.step("connect", 1, session_kept=True)
        expect(s.err == "CertValidationFailed", "the second connect() should have been refused for its fingerprint: %r" % s)
        expect(r.step("store").ok, "the upload on the first session failed: %r" % r.step("store"))
        expect(r.step("retr").ok, "the download on the first session failed: %r" % r.step("retr"))
    # The same for a discoverFingerprint() without a port and a begin() without a network.
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 2000, "port", 0, "discover", "nonet",
                  "retr", "a.bin", 2000, "quit")
        d = r.step("discover", session_kept=True)
        expect(d.err == "ConnectionFailed", "discoverFingerprint() without a port should have been refused: %r" % d)
        b = r.step("nonet", session_kept=True)
        expect(b.err == "NetworkNotInitialized", "begin() without a network should have been refused: %r" % b)
        expect(r.step("retr").ok, "the download on the first session failed: %r" % r.step("retr"))
        expect(r.step("quit").ok, "%r" % r.step("quit"))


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


@check("F14b", "mkd() in a folder that is missing fails, also when the server says that it does not exist")
def _f14b():
    for text in ("550 The parent directory does not exist.", "550 k1: No such file or directory"):
        with Fake("mkd-no-parent=" + text.replace(" ", "_")) as f:
            r = drive(f.port, "begin", "connect", "mkd", "k1/k2", "mkd", "k1", "mkd", "k1/k2", "alive", "quit")
            s = r.step("mkd", 0)
            expect(not s.ok and s.err == "DirectoryCreateFailed" and text in s.msg,
                   "mkd without its parent folder should have failed with the server's text: %r" % s)
            expect(r.step("mkd", 1).ok and r.step("mkd", 2).ok, "mkd level by level: %r" % r.step("mkd", 2))
            expect(r.step("alive").ok, "the session was not kept: %r" % r.step("alive"))
    with Fake("mkd-exists=550_File_exists.") as f:
        r = drive(f.port, "begin", "connect", "mkd", "k1", "mkd", "k1", "quit")
        expect(r.step("mkd", 1).ok, "mkd of a folder that is there: %r" % r.step("mkd", 1))
        expect("CWD" not in f.text(), "a plain 'File exists' needs no second look")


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


# ---------------------------------------------------------------------------------------------
# What the review of that pull request found.

# A read that brings bytes costs this many microseconds in the two checks below. A PC takes
# replies in faster than the scripted server writes them and finds the connection empty now and
# then; with this cost the marks are there whenever the library looks, as on a slower board.
SLOW_READER_US = 300


@check("flood", "1xx marks sent without a pause do not hold an upload's last reply past its 15 s")
def _flood():
    # Every mark is a whole reply. A wait that looks at the clock and calls the progress hook
    # only while no whole reply is there does neither for as long as the marks keep coming, and
    # then takes the 226 behind them: an upload reported as done after 25 s and more, without
    # one pulse in all that time.
    with Fake("mark-flood=25") as f:
        r = drive(f.port, "shim", "recv_cost_us", SLOW_READER_US, "begin", "connect", "store", "a.bin", 3000, "alive")
        s = r.step("store")
        expect(not s.ok and s.err == "ConnectionFailed", "expected ConnectionFailed: %r" % s)
        expect(14000 <= s.ms <= 17000, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(not r.step("alive").ok, "the session should be closed")


@check("flood5", "nor a given-up download's last reply past its 5 s")
def _flood5():
    # 3,000 bytes into a buffer of 2,000: the download is given up, and the reply the server
    # still owes gets 5 s. The marks go on for 14.
    with Fake("mark-flood=14,seed=seed.bin:3000") as f:
        r = drive(f.port, "shim", "recv_cost_us", SLOW_READER_US, "begin", "connect", "retr", "seed.bin", 2000, "alive")
        s = r.step("retr")
        expect(not s.ok and s.err == "ConnectionFailed", "expected ConnectionFailed: %r" % s)
        expect(s.extra["bytesRead"] == "0", "bytesRead is %s" % s.extra["bytesRead"])
        expect(4500 <= s.ms <= 7500, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(not r.step("alive").ok, "the session should be closed")


@check("alerts", "TLS warning alerts sent without a pause do not hold a handshake past its 15 s")
def _alerts():
    # The TLS layer passes over a warning alert and takes the next record, for as long as bytes
    # are there. Handed all the peer sends, it stays in one call for as long as the alerts keep
    # coming: connect() without a pulse for 25 s and more, and that before a certificate is seen.
    # A read costs 50 microseconds here (see SLOW_READER_US). Every alert is two reads, and one
    # call may take in 2,633 alerts, so a higher cost would make the calls themselves long.
    with Fake("alert-flood=25") as f:
        r = drive(f.port, "shim", "recv_cost_us", 50, "begin", "connect")
        s = r.step("connect")
        expect(not s.ok and s.err == "ControlTlsHandshakeFailed", "expected ControlTlsHandshakeFailed: %r" % s)
        expect(14000 <= s.ms <= 16500, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(r.end.get("live") == "0", "a socket was left open: " + str(r.end))


def _stalled_upload(*knobs):
    # The server takes the data connection and reads nothing for 45 s. Its receive buffer and
    # this side's kernel buffer hold a few KB, so it is the kernel that has no room for the
    # writer's bytes. The library has to be told so, and not be kept waiting for the server.
    with Fake("stor-stall=45") as f:
        r = drive(f.port, "shim", "kernel_sndbuf", 4096, *knobs,
                  "begin", "connect", "store", "a.bin", 1000000, "alive")
        s = r.step("store")
        expect(not s.ok and s.err == "ConnectionFailed", "expected ConnectionFailed: %r" % s)
        # 15 s in which no byte is taken, 5 s for the reply the server still owes, a second a close
        expect(19000 <= s.ms <= 24000, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(not r.step("alive").ok, "the session should be closed")
        return r


@check("stall-up", "an upload whose receiver stops reading is given up after 15 s, with pulses")
def _stall_up():
    _stalled_upload()


@check("stall-upm", "the same through the model of the Opta's 1,072 byte send buffer")
def _stall_upm():
    r = _stalled_upload("shim", "sndbuf", 1072, "shim", "rtt_us", 300)
    # the stand-in counts the writes that the kernel had no room for; the real stack has no such count
    if "kernel_full" in r.end:
        expect(int(r.end["kernel_full"]) > 0, "the kernel never held the writer up: only the model did")


@check("pause-up", "an upload whose receiver pauses for 4 s goes on after it and arrives whole")
def _pause_up():
    # the writer is told "would block" for 4 s, with and without the model, and nothing of the
    # file may be lost or sent twice over it
    for knobs in ((), ("shim", "sndbuf", 1072, "shim", "rtt_us", 300)):
        with Fake("stor-stall=4") as f:
            r = drive(f.port, "shim", "kernel_sndbuf", 4096, *knobs, "begin", "connect",
                      "store", "a.bin", 200000, "size", "a.bin", "retr", "a.bin", 200001, "quit")
            s, g = r.step("store"), r.step("retr")
            expect(s.ok, "the upload failed: %r" % s)
            expect(3500 <= s.ms <= 12000, "took %d ms" % s.ms)
            expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
            expect(r.step("size").extra["bytes"] == "200000", "SIZE says %s" % r.step("size").extra["bytes"])
            expect(g.ok and g.extra["sum"] == s.extra["sum"], "what arrived is not what was sent: %r" % g)
            if "kernel_full" in r.end:
                expect(int(r.end["kernel_full"]) > 0, "the kernel never held the writer up")


@check("drip", "a reply that comes a byte to a TLS record, without end, is given up after 15 s, with pulses")
def _drip():
    # A look at the control connection takes in up to 512 bytes of a reply. That is no time at
    # all when the bytes are there, but a byte can be dear: here every byte is a TLS record of
    # its own, two reads, and a read costs 5 ms (see SLOW_READER_US), so 512 bytes are 5 s in
    # which nobody looks at the clock or calls the progress hook. A server can make a byte much
    # dearer than that with records that the TLS layer passes over. So a look also gives way
    # after 10 ms.
    with Fake("size-drip=25,seed=seed.bin:100") as f:
        r = drive(f.port, "begin", "connect", "shim", "recv_cost_us", 5000, "size", "seed.bin", "alive")
        s = r.step("size")
        expect(not s.ok and s.err == "ConnectionFailed", "expected ConnectionFailed: %r" % s)
        expect("No reply" in s.msg, "the message is %r" % s.msg)
        expect(14000 <= s.ms <= 17000, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(not r.step("alive").ok, "the session should be closed")


@check("quiet226", "the reply that ends a download does not give the download another 15 s")
def _quiet226():
    # The server sends no byte of the file, the 226 after 8 s, and leaves the data connection
    # open. The 15 s are for bytes of the file: the reply is not one, so they end 15 s after
    # the download began and not 15 s after the reply. The reply has been taken by then, so
    # the session stays in step.
    with Fake("retr-reply-only=8,seed=seed.bin:3000") as f:
        r = drive(f.port, "begin", "connect", "retr", "seed.bin", 4000, "alive", "quit")
        s = r.step("retr")
        expect(not s.ok and s.err == "TransferFailed", "expected TransferFailed: %r" % s)
        expect(s.extra["bytesRead"] == "0", "bytesRead is %s" % s.extra["bytesRead"])
        expect(14000 <= s.ms <= 17500, "took %d ms" % s.ms)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
        expect(r.step("alive").ok, "the session should be kept: %r" % r.step("alive"))
        expect(r.step("quit").ok, "%r" % r.step("quit"))


@check("quit", "a QUIT that the server refuses is a failed step, and the connection is closed all the same")
def _quit():
    # quit() returns nothing and tells of a refused QUIT through lastError() alone. The driver
    # has to count that, or a run whose session did not end as asked ends with exit code 0.
    with Fake("quit-refused") as f:
        r = drive(f.port, "begin", "connect", "quit", "size", "a.bin")
        q = r.step("quit")
        expect(not q.ok and q.err == "QuitFailed", "expected QuitFailed: %r" % q)
        # QuitFailed is not a code that ftpsIsSessionDead() takes for a closed session, and the
        # session is closed all the same (README): the next command finds none, and the server
        # does not hear of it.
        expect(not q.dead and q.live == 0, "after quit() the session should be closed under a code "
               "that ftpsIsSessionDead() does not know: %r" % q)
        n = r.step("size")
        expect(not n.ok and n.err == "ConnectionFailed", "a command after quit() should find no session: %r" % n)
        expect("<- SIZE" not in f.text(), "a command after quit() was sent to the server")
        expect(r.end.get("failures") == "2", "the last line counts %s failed steps" % r.end.get("failures"))
        expect(r.end.get("live") == "0", "a socket was left open: " + str(r.end))
    with Fake() as f:
        r = drive(f.port, "begin", "connect", "quit")
        expect(r.step("quit").ok and r.step("quit").err == "None", "%r" % r.step("quit"))


@check("build", "a compiler that fails stops the build, and no library is made of the rest")
def _build():
    # build.sh compiles Mbed TLS with several compilers side by side and keeps the library for
    # every later build. Here Mbed TLS is two small sources. With the second one broken there
    # must be no library afterwards: one made of the first source alone would be taken for the
    # whole library by every later build.
    def build(name, second):
        work = os.path.join(ARGS.logs, "build-%s-%d" % (name, os.getpid()))
        shutil.rmtree(work, ignore_errors=True)
        source = os.path.join(work, "mbed-os", "connectivity", "mbedtls", "source")
        os.makedirs(source)
        with open(os.path.join(source, "first.c"), "w") as f:
            f.write("int first(void) { return 1; }\n")
        with open(os.path.join(source, "second.c"), "w") as f:
            f.write(second)
        p = subprocess.run(["bash", os.path.join(HERE, "build.sh"), work],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        return work, os.path.join(work, "build", "libmbedtls.a"), p.returncode, p.stdout.decode("utf-8", "replace")

    # The rest of the build fails in both runs: this tree has nothing but the two sources.
    work, lib, code, out = build("whole", "int second(void) { return 2; }\n")
    expect(os.path.exists(lib), "two sources that compile gave no library:\n" + out)
    members = subprocess.run(["ar", "t", lib], stdout=subprocess.PIPE).stdout.decode().split()
    expect(sorted(members) == ["first.o", "second.o"], "the library holds %s" % members)
    shutil.rmtree(work, ignore_errors=True)

    work, lib, code, out = build("broken", "#error this source does not compile\n")
    expect("this source does not compile" in out, "the broken source was not compiled:\n" + out)
    expect(code != 0, "the build ended with exit code 0 after a compiler failed:\n" + out)
    expect(not os.path.exists(lib), "a library was made without the source that failed:\n" + out)
    shutil.rmtree(work, ignore_errors=True)


# A stand-in for the driver that prints a good run and then goes wrong in the way named last.
BAD_DRIVER = r'''
import os, signal, sys, time
how = sys.argv[-1]
line = '%-28s => %-4s err=%s dead=%d nsapi=0 ms=1 pulses=1 maxgap_ms=0 live=%d objs=0 phase=idle msg=""'
print(line % ("alive", "ok", "None", 0, 1))
# a run in which a step failed: the step, its code, what ftpsIsSessionDead() makes of the code,
# and the sockets that are open after it
failed = {
    "failstep": ("size a.bin", "SizeQueryFailed", 0, 1),     # an honest one: the session goes on
    "adrift": ("size a.bin", "SizeQueryFailed", 0, 0),       # the code says open, and nothing is
    "lingering": ("size a.bin", "ConnectionFailed", 1, 1),   # the code says closed, and a socket is open
    "quitopen": ("quit", "QuitFailed", 0, 1),                # a quit() that left a socket open
}
if how in failed:
    cmd, err, dead, live = failed[how]
    print(line % (cmd, "FAIL", err, dead, live))
    print("end: failures=1 live=%d" % live, flush=True)
    sys.exit(1)
if how == "quitopen-ok":    # the same after a QUIT that the server took
    print(line % ("quit", "ok", "None", 0, 1))
print("end: failures=0 live=1", flush=True)
if how == "hang":
    time.sleep(600)
elif how == "crash":
    os.kill(os.getpid(), signal.SIGSEGV)
elif how in ("2", "1"):
    sys.exit(int(how))
'''


@check("tools", "a driver that hangs or crashes after its last line, or a server that stopped, fails a check")
def _tools():
    path = os.path.join(ARGS.logs, "bad_driver_%d.py" % os.getpid())
    with open(path, "w") as f:
        f.write(BAD_DRIVER)
    bad = [sys.executable, path]

    def refused(how, does, wanted, **kw):
        try:
            r = drive(1, how, program=bad, **kw)
        except Failed as e:
            expect(wanted in str(e), "a driver that %s was refused, but not for that: %s" % (does, e))
            return
        raise Failed("a driver that %s after a good last line passed:\n%s" % (does, r.out))

    r = drive(1, "well", program=bad)
    expect(r.step("alive").ok and r.end.get("failures") == "0", "the stand-in driver's good run was not read: " + r.out)
    refused("hang", "hangs", "did not end within", timeout=3)
    refused("crash", "crashes", "ended abnormally")
    # 2 is the driver's answer to a command it does not know
    refused("2", "ends with exit code 2", "ended abnormally")
    # 1 says "a command failed", and the last line counted none
    refused("1", "ends with exit code 1", "does not fit")

    # A failed step that a check does not ask for fails that check, and one it asks for does not.
    def careless():
        drive(1, "failstep", program=bad)

    def careful():
        r = drive(1, "failstep", program=bad)
        expect(not r.step("size").ok, "the stand-in driver's failed step was not read: " + r.out)

    try:
        run_check(careless)
    except Failed as e:
        expect("did not look at" in str(e), "a check that overlooked a failed step was refused, but not for that: %s" % e)
    else:
        raise Failed("a check passed with a failed step that it did not look at")
    run_check(careful)

    # A failed step whose error code does not fit the session it left behind fails the check,
    # also one that looked at the step. The one case that may differ is a call that the check
    # expects to be refused for its arguments while a session is open (session_kept).
    def looks_at(how, word, **kw):
        def fn():
            r = drive(1, how, program=bad)
            expect(not r.step(word, **kw).ok, "the stand-in driver's failed step was not read: " + r.out)
        return fn

    for how, word, what in (("adrift", "size", "a code that says open, and no socket open"),
                            ("lingering", "size", "a code that says closed, and a socket open"),
                            ("quitopen", "quit", "a socket open after a quit() that failed")):
        try:
            run_check(looks_at(how, word))
        except Failed as e:
            expect("does not fit" in str(e), "a step with %s was refused, but not for that: %s" % (what, e))
        else:
            raise Failed("a check passed with a failed step that left %s" % what)
    try:
        run_check(lambda: drive(1, "quitopen-ok", program=bad))
    except Failed as e:
        expect("does not fit" in str(e), "a socket open after a quit() that worked was refused, but not for that: %s" % e)
    else:
        raise Failed("a check passed with a socket open after a quit() that worked")
    run_check(looks_at("lingering", "size", session_kept=True))
    try:
        run_check(looks_at("failstep", "size", session_kept=True))
    except Failed as e:
        expect("expected a refusal" in str(e), "session_kept for a code that says open was refused, but not for that: %s" % e)
    else:
        raise Failed("a check passed that expected a session kept under a code that says open")

    # "hangup=soon" is a fault in the script: the server stops at the first command after the
    # login, and the driver sees a closed connection, which is what a check like F6 asks for.
    try:
        with Fake("hangup=soon") as f:
            r = drive(f.port, "begin", "connect")
            expect(not r.step("connect").ok, "connect() worked against a server that stopped: %r" % r.step("connect"))
    except Failed as e:
        expect("ended by itself" in str(e), "a server that stopped was not noticed: %s" % e)
    else:
        raise Failed("a scripted server that stopped by itself went unnoticed")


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
    unknown = sorted(only - set(c[0] for c in CHECKS))
    if unknown:
        # a name that fits no check would otherwise run nothing and report that nothing failed
        print("no check is called %s (--list shows the names)" % ", ".join(unknown))
        return 2
    todo = [c for c in CHECKS if not only or c[0] in only]

    def one(c):
        name, title, fn = c
        t0 = time.time()
        try:
            run_check(fn)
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
