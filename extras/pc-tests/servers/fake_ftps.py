# SPDX-License-Identifier: CC0-1.0
#
# Scripted explicit-FTPS server for fault injection (see ../README.md).
# Usage: python3 fake_ftps.py PORT CERT_AND_KEY.pem [scenario,scenario=value,...]
# It listens on FTPS_BIND (default 127.0.0.1); the login is ftptest / secret.
# One control connection at a time, files kept in memory. Every command and
# reply is logged with a time stamp. A session that ends because the connection
# failed or the client went away is logged and the server goes on. An error of
# the script itself ends the whole server with exit code 3, so that no check
# takes the closed connection for the library's doing.
# Scenarios (comma separated, argv[3]):
#   silent-banner        accept the connection, never say anything
#   slow-banner=S        send the banner after S seconds
#   long-banner=N        send a multi-line banner of about N bytes
#   tls13                offer TLS 1.3 only
#   tls-stall            accept AUTH TLS, then never start the handshake
#   close-after-login    close the control connection cleanly after PASS
#   reset-after-login    reset the control connection after PASS
#   idle421=N            answer the Nth command after login with 421, close
#   hangup=N             close the control connection at the Nth command after login, unanswered
#   late226=S            after an upload, send the final reply S seconds late
#   no226                after an upload, never send the final reply
#   stor-451             after an upload, answer 451
#   pasv-noparen         PASV answer without parentheses
#   pasv-ip=a.b.c.d      PASV answer names another address
#   data-no-accept       never accept the data connection
#   retr-no-notify       end a download without TLS close_notify
#   retr-stall=S         stall S seconds in the middle of a download
#   multiline            multi-line answers to PASS and MKD
#   size-slow=S          answer SIZE after S seconds
#   mkd-exists=TEXT      answer MKD of an existing folder with TEXT
#   mkd-no-parent=TEXT   refuse MKD in a folder that is not there, with TEXT
#   data-linger=S        after an upload, keep the data connection open S seconds
#                        (the final reply is sent at once)
#   data-no-accept-secs=S  with data-no-accept: answer 425 after S seconds (default 40)
#   data-reset           close the data connection as soon as it is accepted, then answer 425
#   reuse-required       finish the TLS handshake on the data connection, then refuse it like
#                        vsftpd does when the session is not reused (522)
#   strict-eof           an upload that ends without TLS close_notify is answered 426 and dropped
#   half-reply=S         answer SIZE after S seconds with half a line, and never finish it
#   retr-truncate=K      send only the first K bytes of a download, end it without close_notify,
#                        and still answer 226
#   retr-abort=K         send only the first K bytes of a download, then answer 426
#   early226             send the 226 of a download before its second half
#   stale-after-size     after a SIZE answer send a second, unasked reply
#   seed=NAME:BYTES      start with a file of that name and size
#   pasv-seven           PASV answer with seven numbers instead of six
#   second-mark          send a second 1xx mark before the reply that ends a transfer
#   mark-flood=S         before the reply that ends a transfer, send 1xx marks for S seconds,
#                        one right after the other
#   stor-stall=S         take an upload's data connection, then read nothing for S seconds; the
#                        connection's receive buffer is small, so the sender is soon held up
#   alert-flood=S        accept AUTH TLS, then send TLS warning alerts for S seconds, one right
#                        after the other, in place of the handshake (a TLS client passes over
#                        such a record and goes on to the next)
#   size-drip=S          answer SIZE with a reply of many lines that has no last line, for S
#                        seconds, every byte of it in a TLS record of its own
#   retr-reply-only=S    send no byte of a download: after S seconds only the 226, and leave the
#                        data connection open until the client closes it
#   quit-refused         answer QUIT with 500
import os, socket, ssl, sys, time, threading, traceback

BIND = os.environ.get("FTPS_BIND", "127.0.0.1")   # the address to listen on

port = int(sys.argv[1]); pem = sys.argv[2]
scn = {}
for item in (sys.argv[3] if len(sys.argv) > 3 else "").split(","):
    if not item:
        continue
    k, _, v = item.partition("=")
    scn[k] = v if v else "1"

t0 = time.time()
def log(msg):
    sys.stderr.write("%8.3f %s\n" % (time.time() - t0, msg)); sys.stderr.flush()

def make_ctx(tag):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(pem)
    if "tls13" in scn:
        ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    def sni_cb(sslobj, name, context):
        log("%s SNI=%r" % (tag, name))
        return None
    ctx.sni_callback = sni_cb
    return ctx

files = {}; dirs = set(["/"])
if "seed" in scn:
    seed_name, _, seed_bytes = scn["seed"].partition(":")
    files["/" + seed_name] = bytes((i * 7 + 3) & 255 for i in range(int(seed_bytes or "0")))

class Session:
    def __init__(self, conn):
        self.c = conn; self.buf = b""; self.pasv = None; self.logged = False
        self.rnfr = None; self.cmds_after_login = 0; self.cwd = "/"
    def send(self, line):
        log("-> " + line.replace("\r\n", "\\r\\n"))
        self.c.sendall((line + "\r\n").encode())
    def readline(self):
        while b"\n" not in self.buf:
            d = self.c.recv(4096)
            if not d:
                return None
            self.buf += d
        line, _, self.buf = self.buf.partition(b"\n")
        return line.rstrip(b"\r").decode("latin-1")
    def before_final(self):
        # what the scenarios put in front of the reply that ends a transfer
        if "second-mark" in scn: self.send("125 Still working on it.")
        if "mark-flood" in scn:
            secs = float(scn["mark-flood"]); marks = 0
            block = b"125 Still working on it.\r\n" * 20
            log("-> 1xx marks, one right after the other, for %s s" % scn["mark-flood"])
            end = time.time() + secs
            try:
                while time.time() < end:
                    self.c.sendall(block); marks += 20
            finally:
                log("-> %d marks sent" % marks)
    def norm(self, p):
        if not p.startswith("/"):
            p = self.cwd.rstrip("/") + "/" + p
        return p.rstrip("/") or "/"
    def data_conn(self):
        if self.pasv is None:
            self.send("425 Use PASV first."); return None
        if "data-reset" in scn:
            self.send("150 Opening data connection.")
            self.pasv.settimeout(20)
            try:
                d, _ = self.pasv.accept(); d.close()
            except socket.timeout:
                pass
            self.pasv.close(); self.pasv = None
            time.sleep(0.2)
            self.send("425 Can't open data connection."); return None
        if "data-no-accept" in scn:
            self.send("150 Opening data connection.")
            time.sleep(float(scn.get("data-no-accept-secs", "40")))
            self.pasv.close(); self.pasv = None
            self.send("425 Can't open data connection."); return None
        self.send("150 Opening data connection.")
        self.pasv.settimeout(20)
        try:
            d, _ = self.pasv.accept()
        except socket.timeout:
            self.send("425 Can't open data connection."); self.pasv.close(); self.pasv = None; return None
        self.pasv.close(); self.pasv = None
        try:
            d = make_ctx("data").wrap_socket(d, server_side=True, suppress_ragged_eofs=False)
        except Exception as e:
            log("data TLS failed: %r" % (e,)); self.send("425 TLS failed on data connection."); return None
        log("data TLS up: %s %s reused=%s" % (d.version(), d.cipher()[0], d.session_reused))
        if "reuse-required" in scn and not d.session_reused:
            try: d.close()
            except Exception: pass
            self.send("522 SSL connection failed: session reuse required"); return None
        return d
    def run(self):
        if "silent-banner" in scn:
            log("silent: holding the connection"); time.sleep(float(scn.get("hold", "60"))); return
        if "slow-banner" in scn:
            time.sleep(float(scn["slow-banner"]))
        if "long-banner" in scn:
            n = int(scn["long-banner"]); lines = []
            while sum(len(x) + 2 for x in lines) < n:
                lines.append("220-" + "welcome to the long banner line %03d " % len(lines) + "x" * 30)
            lines.append("220 ready")
            self.send("\r\n".join(lines))
        else:
            self.send("220 fake FTPS ready")
        while True:
            line = self.readline()
            if line is None:
                log("control: closed by client"); return
            log("<- " + (line if not line.upper().startswith("PASS") else "PASS ****"))
            cmd, _, arg = line.partition(" "); cmd = cmd.upper()
            if self.logged:
                self.cmds_after_login += 1
                if "hangup" in scn and self.cmds_after_login == int(scn["hangup"]):
                    log("closing control without an answer")
                    try: self.c.unwrap()
                    except Exception: pass
                    return
                if "idle421" in scn and self.cmds_after_login == int(scn["idle421"]):
                    self.send("421 Timeout (no activity): closing control connection.")
                    try: self.c.unwrap()
                    except Exception: pass
                    return
            if cmd == "AUTH":
                self.send("234 AUTH TLS ok")
                if "alert-flood" in scn:
                    # a record of the type alert (21), TLS 1.2, 2 bytes: warning (1), user_canceled (90)
                    block = bytes([21, 3, 3, 0, 2, 1, 90]) * 100; alerts = 0
                    log("-> TLS warning alerts, one right after the other, for %s s" % scn["alert-flood"])
                    end = time.time() + float(scn["alert-flood"])
                    try:
                        while time.time() < end:
                            self.c.sendall(block); alerts += 100
                    finally:
                        log("-> %d alerts sent" % alerts)
                    return
                if "tls-stall" in scn:
                    log("holding the connection without a handshake"); time.sleep(float(scn.get("hold", "60"))); return
                try:
                    self.c = make_ctx("ctrl").wrap_socket(self.c, server_side=True)
                except Exception as e:
                    log("control TLS failed: %r" % (e,)); return
                log("control TLS up: %s %s" % (self.c.version(), self.c.cipher()[0]))
            elif cmd == "PBSZ": self.send("200 PBSZ=0")
            elif cmd == "PROT": self.send("200 PROT P ok")
            elif cmd == "USER": self.send("331 Password required")
            elif cmd == "PASS":
                if "multiline" in scn:
                    self.send("230-Welcome\r\n230-second line\r\n 230 looks like a code but is not\r\n230 Logged in")
                else:
                    self.send("230 Logged in")
                self.logged = True
                if "close-after-login" in scn:
                    time.sleep(0.3); log("closing control cleanly")
                    try: self.c.unwrap()
                    except Exception as e: log("unwrap: %r" % (e,))
                    return
                if "reset-after-login" in scn:
                    time.sleep(0.3); log("resetting control")
                    import struct
                    self.c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); return
            elif cmd == "TYPE": self.send("200 Type set")
            elif cmd == "NOOP": self.send("200 NOOP ok")
            elif cmd == "PASV":
                if self.pasv: self.pasv.close()
                self.pasv = socket.socket()
                if "stor-stall" in scn:
                    # set before listen(), so that the data connection has it from its first byte
                    self.pasv.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
                self.pasv.bind((BIND, 0)); self.pasv.listen(1)
                p = self.pasv.getsockname()[1]
                ip = scn.get("pasv-ip", BIND).replace(".", ",")
                if "pasv-seven" in scn:
                    self.send("227 Entering Passive Mode (10,%s,%d,%d)." % (ip, p >> 8, p & 255))
                elif "pasv-noparen" in scn:
                    self.send("227 Entering Passive Mode %s,%d,%d" % (ip, p >> 8, p & 255))
                else:
                    self.send("227 Entering Passive Mode (%s,%d,%d)." % (ip, p >> 8, p & 255))
            elif cmd == "STOR":
                d = self.data_conn()
                if d is None: continue
                data = b""; clean = True
                if "stor-stall" in scn:
                    log("upload %s: reading nothing for %s s" % (arg, scn["stor-stall"]))
                    time.sleep(float(scn["stor-stall"]))
                try:
                    while True:
                        chunk = d.recv(65536)
                        if not chunk: break
                        data += chunk
                except ssl.SSLError as e:
                    clean = False; log("upload ended with TLS error: %r" % (e,))
                except OSError as e:
                    clean = False; log("upload ended with socket error: %r" % (e,))
                log("upload %s: %d bytes, clean_end=%s" % (arg, len(data), clean))
                if "data-linger" in scn:
                    # hold the data connection open (no FIN from this side) for a while
                    def later(sock=d):
                        try: sock.close()
                        except Exception: pass
                    threading.Timer(float(scn["data-linger"]), later).start()
                    log("holding the data connection open for %s s" % scn["data-linger"])
                else:
                    try: d.close()
                    except Exception: pass
                if "strict-eof" in scn and not clean:
                    self.send("426 Failure reading network stream."); continue
                files[self.norm(arg)] = data
                if "no226" in scn: continue
                if "late226" in scn: time.sleep(float(scn["late226"]))
                self.before_final()
                if "stor-451" in scn: self.send("451 Requested action aborted: local error in processing.")
                else: self.send("226 Transfer complete")
            elif cmd == "RETR":
                p = self.norm(arg)
                if p not in files: self.send("550 No such file."); continue
                d = self.data_conn()
                if d is None: continue
                data = files[p]
                if "retr-reply-only" in scn:
                    time.sleep(float(scn["retr-reply-only"]))
                    self.send("226 Transfer complete")
                    d.settimeout(60)
                    try:
                        while d.recv(4096): pass
                        log("data connection: closed by the client")
                    except OSError as e:
                        log("data connection: %r" % (e,))
                    try: d.close()
                    except OSError: pass
                    continue
                try:
                    if "retr-truncate" in scn or "retr-abort" in scn:
                        cut = int(scn.get("retr-truncate", scn.get("retr-abort")))
                        d.sendall(data[:cut]); time.sleep(0.2)
                        raw = d.detach(); socket.socket(fileno=raw).close()
                        if "retr-abort" in scn:
                            self.send("426 Connection closed; transfer aborted."); continue
                    elif "retr-stall" in scn:
                        half = len(data) // 2
                        d.sendall(data[:half]); time.sleep(float(scn["retr-stall"])); d.sendall(data[half:])
                    elif "early226" in scn:
                        half = len(data) // 2
                        d.sendall(data[:half]); self.send("226 Transfer complete"); time.sleep(0.3); d.sendall(data[half:])
                    else:
                        d.sendall(data)
                    if "retr-truncate" in scn or "retr-abort" in scn:
                        pass
                    elif "retr-no-notify" in scn:
                        raw = d.detach(); socket.socket(fileno=raw).close()
                    else:
                        d.unwrap().close() if hasattr(d, "unwrap") else d.close()
                except Exception as e:
                    log("download error: %r" % (e,))
                self.before_final()
                if "early226" not in scn: self.send("226 Transfer complete")
            elif cmd in ("LIST", "MLSD", "NLST"):
                d = self.data_conn()
                if d is None: continue
                text = "".join("type=file;size=%d; %s\r\n" % (len(v), k.rsplit("/", 1)[-1]) for k, v in sorted(files.items()))
                try:
                    d.sendall(text.encode()); d.unwrap().close()
                except Exception as e:
                    log("list error: %r" % (e,))
                self.before_final()
                self.send("226 Transfer complete")
            elif cmd == "SIZE":
                if "size-slow" in scn and not ("size-slow-once" in scn and getattr(self, "size_done", False)):
                    self.size_done = True; time.sleep(float(scn["size-slow"]))
                p = self.norm(arg)
                if "size-drip" in scn:
                    line = b"213-still counting\r\n"; sent = 0
                    log("-> a reply without a last line, a TLS record for every byte, for %s s" % scn["size-drip"])
                    end = time.time() + float(scn["size-drip"])
                    try:
                        while time.time() < end:
                            for i in range(len(line)):
                                self.c.send(line[i:i + 1])
                            sent += len(line)
                    finally:
                        log("-> %d bytes sent" % sent)
                    return
                if "half-reply" in scn:
                    time.sleep(float(scn["half-reply"]))
                    log("-> half a reply, and no more"); self.c.sendall(b"213 1"); time.sleep(float(scn.get("hold", "60"))); return
                if p in files: self.send("213 %d" % len(files[p]))
                else: self.send("550 Could not get file size.")
                if "stale-after-size" in scn: self.send("226 Transfer complete")
            elif cmd == "MKD":
                p = self.norm(arg)
                if p in dirs:
                    self.send(scn.get("mkd-exists", "550 Create directory operation failed.").replace("_", " "))
                elif "mkd-no-parent" in scn and (p.rsplit("/", 1)[0] or "/") not in dirs:
                    self.send(scn["mkd-no-parent"].replace("_", " "))
                else:
                    dirs.add(p)
                    if "multiline" in scn: self.send("257-\"%s\" created\r\n257 done" % p)
                    else: self.send("257 \"%s\" created" % p)
            elif cmd == "DELE":
                p = self.norm(arg)
                if p in files: del files[p]; self.send("250 Deleted")
                else: self.send("550 No such file.")
            elif cmd == "RMD":
                p = self.norm(arg)
                if p in dirs and p != "/": dirs.discard(p); self.send("250 Removed")
                else: self.send("550 Remove directory operation failed.")
            elif cmd == "PWD": self.send('257 "%s" is the current directory' % self.cwd.replace('"', '""'))
            elif cmd == "CWD":
                p = self.norm(arg)
                if p in dirs: self.cwd = p; self.send("250 Directory successfully changed.")
                else: self.send("550 Failed to change directory.")
            elif cmd == "RNFR": self.rnfr = self.norm(arg); self.send("350 Ready for RNTO")
            elif cmd == "RNTO":
                if self.rnfr in files: files[self.norm(arg)] = files.pop(self.rnfr); self.send("250 Renamed")
                else: self.send("550 Rename failed.")
            elif cmd == "QUIT":
                if "quit-refused" in scn: self.send("500 Not now."); continue
                self.send("221 Bye")
                try: self.c.unwrap()
                except Exception: pass
                return
            else:
                self.send("502 Command not implemented.")

srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind((BIND, port)); srv.listen(8)
log("fake FTPS on %d scenarios=%r" % (port, scn))
while True:
    conn, addr = srv.accept()
    log("control: connection from %s:%d" % addr)
    def handle(conn=conn):
        s = Session(conn)
        try:
            s.run()
        except OSError as e:
            # the connection failed or the client went away (ssl.SSLError is an OSError too)
            log("session ended: %r" % (e,))
        except Exception:
            log("script error, the server stops:\n" + traceback.format_exc())
            os._exit(3)
        finally:
            try: s.c.close()
            except Exception: pass
            log("control: session over")
    threading.Thread(target=handle, daemon=True).start()
