# FTPSclientOPTA

[![Check Arduino](https://github.com/dorkmo/FTPSclientOPTA/actions/workflows/check-arduino.yml/badge.svg)](https://github.com/dorkmo/FTPSclientOPTA/actions/workflows/check-arduino.yml)
[![Compile Examples](https://github.com/dorkmo/FTPSclientOPTA/actions/workflows/compile-examples.yml/badge.svg)](https://github.com/dorkmo/FTPSclientOPTA/actions/workflows/compile-examples.yml)
[![PC Tests](https://github.com/dorkmo/FTPSclientOPTA/actions/workflows/pc-tests.yml/badge.svg)](https://github.com/dorkmo/FTPSclientOPTA/actions/workflows/pc-tests.yml)

An FTPS client library for the Arduino Opta: it uploads, downloads and manages files on an FTP server through an encrypted connection (Explicit FTPS, `AUTH TLS`). It uses the board's Ethernet port and the network stack of the Opta core.

> [!NOTE]
> The library has passed all core operations (connect, mkdir, upload, size, download, quit) on a real Arduino Opta against a pyftpdlib FTPS server. Other servers have not been tried on a board yet, and the changes of 0.4.0 have been tested on a PC only so far (see [Current Status](#current-status)).

## What It Does

- Explicit FTPS over Ethernet, in passive mode, with protected data connections (`PBSZ 0`, `PROT P`)
- Upload and download of a file that fits in RAM, in binary mode
- List, delete, rename or move, make and remove folders, ask for a file's size
- Trust by the SHA-256 fingerprint of the server's certificate, or by an imported certificate (PEM)
- Read a server's fingerprint once, so that a sketch can offer it for confirmation
- Error codes and texts that say whether the session can be used further, and helpers for retries

It is a library for one job. Settings pages, stored settings, and rules for what to back up and when belong to the sketch.

## What It Does Not Do

- Implicit FTPS, active mode, or plain FTP: there is no silent fallback to an unencrypted connection
- Files larger than the RAM buffer that the sketch gives it
- Copying whole folders by itself
- Boards other than the Arduino Opta

The public configuration has no `securityMode` or `passiveMode` switch, so that a sketch cannot rely on a mode that does not exist.

**Ideas for later:** transfers in pieces for large files, reuse of the TLS session (some servers ask for it, see [Limitations](#limitations)), Implicit FTPS, and tests against more servers. Active mode comes last: it is awkward behind firewalls, and a NAS on the same network does not need it.

## Requirements

- An Arduino Opta with an Ethernet connection
- The board package `arduino:mbed_opta`, 4.5.0 or later. It brings the network stack and the Ethernet library
- An FTP server that offers Explicit FTPS in passive mode

## Installation

In the Arduino IDE: **Sketch → Include Library → Manage Libraries**, search for `FTPSclientOPTA`. Or download the `.zip` of a [release](https://github.com/dorkmo/FTPSclientOPTA/releases) and add it with **Add .ZIP Library**.

## Usage

```cpp
FtpsServerConfig config;
config.host = "192.168.1.100";
config.port = 21;
config.user = "user";
config.password = "pass";
config.tlsServerName = "nas.local";
config.trustMode = FtpsTrustMode::Fingerprint;
config.fingerprint = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
// The certificate is always checked. There is no way to switch that off.
config.validateServerCert = true;

FtpsClient client;
char error[96];

if (!client.begin(Ethernet.getNetwork(), error, sizeof(error))) {
	Serial.println(error);
	return;
}

if (client.connect(config, error, sizeof(error))) {
	client.mkd("/backup", error, sizeof(error));

	const uint8_t payload[] = "{}";
	client.store(
			"/backup/config.json",
			payload,
			sizeof(payload) - 1,
			error,
			sizeof(error));

	size_t remoteBytes = 0;
	client.size(
			"/backup/config.json",
			remoteBytes,
			error,
			sizeof(error));

	uint8_t buffer[64] = {};
	size_t bytesRead = 0;
	client.retrieve(
			"/backup/config.json",
			buffer,
			sizeof(buffer),
			bytesRead,
			error,
			sizeof(error));

	client.quit();
}
```

The public functions are `begin()`, `connect()`, `discoverFingerprint()`, `reconnect()`, `setReconnectBetweenStores()`, `isControlAlive()`, `setTraceCallback()`, `lastPhase()`, `mkd()`, `size()`, `list()`, `dele()`, `rmd()`, `rename()`, `store()`, `retrieve()`, `quit()`, `lastError()`, and `lastNsapiError()`, plus the free function `setFtpsClientProgressHook()`. `begin()` initializes the transport layer with the Mbed `NetworkInterface` and must be called once before `connect()`. `lastError()` returns an `FtpsError` enum for programmatic error handling alongside the human-readable `char*` error buffer. `lastNsapiError()` exposes the most recent socket-layer code (for example `-3005` when LWIP socket-pool pressure causes a transient data-channel open failure). `setTraceCallback()` registers an optional callback that is called at each protocol phase, for diagnostics. For a watchdog use the progress hook: see [Hardware Notes](#hardware-notes).

`FtpsErrors.h` also provides two sketch-level classifier helpers used by multi-file retry loops:

- `ftpsIsSessionDead(err)`
- `ftpsIsTransferRetriable(err, nsapiCode)`

These helpers standardize error classification across projects while keeping retry/backoff policy in the application layer.

### What a failed call leaves behind

A call that returns `false` leaves the session in one of two states, and `lastError()` says which (with the one exception named below):

- **The session is closed.** The control connection was lost, the server said `421`, a reply did not come in time, or a data connection showed a certificate that is not trusted. `lastError()` is then one of the codes for which `ftpsIsSessionDead()` answers true (most often `ConnectionFailed`). Call `connect()` or `reconnect()` before the next command.
- **The session is open and in step.** Every other code: the server refused a command, a transfer failed and the server said so, a path was not accepted. The next command gets its own reply.

A transfer that fails after the server accepted `STOR`, `RETR`, `LIST` or `MLSD` is still owed a reply by the server. The library waits up to 5 seconds for it and puts it into the error text (`... Server reply: 425 ...`). If it does not come, the session is closed, because a reply that arrived later would be taken for the answer to the next command.

Arguments are checked before anything is sent. A path with a line break or another control character, or one too long for a command line (more than 186 characters), fails the call and leaves the session as it is. A `connect()` that is refused for its configuration leaves an open session and the stored configuration untouched.

`ftpsIsSessionDead(lastError())` is a rule for what to do after a call that returned `false`. When it answers false after such a call, the session is open and in step, whichever call it was. It is not a test of whether a session is open, in two respects:

- **The exception: a call that is refused before it does anything.** A `connect()` that is refused for its configuration, a `discoverFingerprint()` that is refused for its arguments and a `begin()` without a network change nothing, so a session that was open before the call is still open and in step. They report it with codes for which the helper answers true: `ConnectionFailed`, `LoginRejected` or `CertValidationFailed`, as a `connect()` that failed on the way does, and `NetworkNotInitialized` from `begin()`. The helper errs on the careful side here, and acting on its answer is safe: `connect()` and `reconnect()` end the open session before they start the new one. A sketch that gives up instead calls `quit()`.
- **`quit()`.** It returns nothing and always ends the session, whatever the server answered. `lastError()` then tells only how the `QUIT` went: `None`, or `QuitFailed` when the answer was not `221` (with no session open, nothing is sent). The helper answers false for both, so it is not a question for after `quit()`.

A `discoverFingerprint()` that is not refused for its arguments ends the session that was open, also when it succeeds.

A failed `retrieve()` or `list()` always reports `bytesRead` as 0. A download that fills the buffer exactly succeeds; one that is larger fails.

## Hardware Notes

**Static IP vs DHCP:** On some Opta boards and network configurations, `Ethernet.begin(mac)` (DHCP) can hang or take a very long time. If your sketch appears stuck at Ethernet init, use a static IP instead:

```cpp
IPAddress ip(192, 168, 1, 50);
IPAddress dns(192, 168, 1, 1);
IPAddress gateway(192, 168, 1, 1);
IPAddress subnet(255, 255, 255, 0);
Ethernet.begin(mac, ip, dns, gateway, subnet);
```

**Watchdog and long operations:** Every wait inside the library has one time limit, and while the library waits it calls a progress hook every few milliseconds. A sketch with a hardware watchdog services it there:

```cpp
#include <mbed.h>

static void ftpsProgress() {
  mbed::Watchdog::get_instance().kick();
}

setFtpsClientProgressHook(ftpsProgress);
```

| Wait | Limit |
|---|---|
| A reply to a command, the banner, the reply that ends a transfer | 15 s |
| A TLS handshake (control or data connection) | 15 s |
| A transfer that stands still (no byte of the file written or read; a reply on the control connection does not count) | 15 s |
| The reply that ends a transfer the library has given up | 5 s, then the session is closed |
| Room in the send buffer for the TLS closing message after an upload | 3 s |

The limit for a transfer is for standing still, not for its length: a transfer that goes on moving, however slowly, is not given up.

A server cannot stretch these limits by keeping the library busy. Further `1xx` replies at the end of a transfer are passed over, but they buy no time and the hook is called for each. The TLS layer is handed at most one record's worth of input (18,437 bytes) per call, so records that it passes over by itself, such as warning alerts, cannot hold a call either. One look at the control connection takes in 512 bytes of a reply at most and starts no further read once 10 ms have passed, so a reply that is costly to read, one TLS record to a byte for example, cannot keep the library from its clock. While such a stream lasts, the hook is called once for every 18 KB of it instead of every few milliseconds.

Three stretches are inside Mbed and outside the library's reach. Nothing of the sketch runs during them, the hook included:

- **The name lookup** at the start of `connect()` and `discoverFingerprint()`, when the host is given as a name. Mbed's resolver waits for the DNS server inside the call. With the Opta core's settings it asks three times and waits 5 s each time, so a DNS server that does not answer holds the call for about 15 s before it fails (read from Mbed's source and the core's settings, not measured). The name is looked up once per session, not once per transfer, and a host given as an IP address is not looked up at all.
- **The TCP connect** of the control connection and of each data connection. Mbed's `connect()` blocks until the network stack itself gives up. Running the Opta's LWIP code on a PC gave about 18 s for a host that does not answer and about 31 s for a host on the same network that is switched off (no ARP answer).
- **Closing a connection whose peer has gone silent** takes up to one second inside the stack.

With a 30 s watchdog a server that is off can therefore reset the board, and a name lookup that is answered on its last try adds its 15 s in front of the connect. A sketch has to cover these calls in another way, for example with a ticker that services the watchdog a bounded number of times while a library call is in progress.

The trace callback (`setTraceCallback()`) reports each protocol phase and is meant for diagnostics. It is called from the calling thread, so what it does adds to the time of the call.

## Trust Model

- SHA-256 leaf-certificate fingerprint pinning
- Imported PEM certificate trust
- Certificate validation required (fail-closed)
- No silent fallback from FTPS to plaintext FTP

## Examples

| Example | What it shows |
|---|---|
| [BasicUpload](examples/BasicUpload/BasicUpload.ino) | Upload one small file |
| [BasicDownload](examples/BasicDownload/BasicDownload.ino) | Download one small file |
| [RetryUpload](examples/RetryUpload/RetryUpload.ino) | Try an upload again only where that can help |
| [PyftpdlibLiveTest](examples/PyftpdlibLiveTest/PyftpdlibLiveTest.ino) | All core operations against a Python FTPS server. The server (`ftps_server.py`) and a script that makes a certificate (`gen_cert.py`) are in the folder: `pip install pyftpdlib pyOpenSSL` and run them |
| [FileZillaLiveTest](examples/FileZillaLiveTest/FileZillaLiveTest.ino) | The same against FileZilla Server |
| [WDMyCloudLiveTest](examples/WDMyCloudLiveTest/WDMyCloudLiveTest.ino) | The same against a WD My Cloud NAS with My Cloud OS 5. Its [guide](examples/WDMyCloudLiveTest/README.md) shows how to switch FTPS on and read the fingerprint |
| [WebHarnessLiveTest](examples/WebHarnessLiveTest/WebHarnessLiveTest.ino) | A small web page on the Opta to change the settings and run single steps without flashing again. A passcode protects it, and it writes a report to download |
| [WebFileManagerLiveTest](examples/WebFileManagerLiveTest/WebFileManagerLiveTest.ino) | The same page with a file manager: list, make folders, delete, move, and copy (only files that fit the example's buffer). It does not list the Opta's own files |
| [FtpsSpikeTest](FtpsSpikeTest/FtpsSpikeTest.ino) | The first experiment, without the library. Kept for reference |

**Change the passcode** in the source of the two web examples before you use them. Their pages are not encrypted: use them on a network that you trust.

## Current Status

The library has been validated on real Arduino Opta hardware:

- All core operations pass: connect, mkd, store, size, retrieve, quit
- SHA-256 fingerprint pinning verified on-device
- Socket lifecycle hardened: ordered tear-down (TCP close → TLS delete
  → TCP delete) prevents Mbed OS hard faults and the historical
  `delete tls` hang
- Every wait while closing a connection has a time limit
- **Multi-file backup verified end-to-end against a pyftpdlib FTPS
  server: 8 uploads, 0 failed in a single session (2026-04-17)**
- Web file manager live validation passed on real Opta against local
  pyftpdlib FTPS (`2026-04-18`): connect, remote list, upload,
  download, copy, move, delete, auth-gate enforcement, bad-fingerprint
  rejection, bad-password rejection, and reconnect-after-server-restart

That validation was made with the versions before 0.4.0. The changes of 0.4.0
(every wait has one time limit and a progress pulse, and a failed call leaves
the session either closed or in step: see [CHANGELOG.md](CHANGELOG.md)) were
found and tested on a PC, with [extras/pc-tests](extras/pc-tests/README.md).
They have not yet been confirmed on a board.

Still to be done on a board:

1. Confirm the changes of 0.4.0
2. Try FileZilla Server, vsftpd and a WD My Cloud PR4100
3. Try trust by an imported certificate

Every sketch in `examples` is compiled on GitHub for each push and pull request.

## Limitations

- No TLS session reuse on data connections. A server that requires it refuses
  every transfer. vsftpd with `require_ssl_reuse=YES` (its default) answers
  `522`, and FileZilla Server is reported to answer `425 Unable to build data
  connection: TLS session of data connection not resumed`; the library
  reports both as `SessionReuseRequired`. ProFTPD without
  `TLSOptions NoSessionReuseRequired` answers `425 Unable to build data
  connection: Operation not permitted`, which does not name the cause and is
  reported as `FinalReplyFailed`. Where the server has a setting for the
  requirement, turn it off. pyftpdlib and Pure-FTPd (the base of the WD My
  Cloud's FTP service) do not ask for reuse.
- Certificate dates are not checked. Mbed OS builds Mbed TLS without
  `MBEDTLS_HAVE_TIME_DATE`, so an expired certificate passes both trust modes.
- `mkd()` creates one level. For `a/b/c` call it for `a`, `a/b` and `a/b/c`.
  A folder that is there already counts as success.
- A whole file is held in RAM for an upload or a download, and a download
  must fit the caller's buffer.
- DHCP can take a long time on some networks: see [Hardware Notes](#hardware-notes).

### Four sockets

The network stack inside the Opta core (`libmbed.a`) is precompiled with four TCP sockets for the whole board. `MBED_CONF_LWIP_SOCKET_MAX` in `variants/OPTA/mbed_config.h` shows the number, but changing it there has no effect.

- An FTPS session needs one socket for commands and a second one during each transfer.
- A web server on the same board takes one for listening and one for each open browser connection. With two browser connections open there is no socket left for a transfer. A sketch that serves pages can stop its server during a backup (`server.end()`, then `server.begin()`).
- When no socket is free, a transfer fails with `DataConnectionFailed`, `lastNsapiError()` is `-3005`, and the trace says `xport:open-failed:-3005`.
- **A server that is slow to close its side** keeps a socket of the Opta busy for up to 20 seconds after a transfer. Try again after 25 seconds, not after 10.
- **A connection that both sides have closed** still waits for two minutes (`TIME_WAIT`), but it does not stand in the way: when all four sockets are taken, the stack gives the longest waiting one to the new connection. No pause between two files is needed for that. Earlier versions of this page asked for 60 seconds.

`SO_LINGER` is not available in this stack: the attempt answers `-3002`, and the trace shows `xport:linger-unsupported:-3002`.

These figures come from the source of Mbed OS 6.17 and from running its network stack with the Opta's settings on a PC, where 30 uploads one right after the other passed against four FTP servers. They have not been measured on a board.

## Tests

`extras/pc-tests` builds the library's own sources on a Linux PC, with Mbed
TLS 2.25.0 and Mbed's TLS socket as in the Opta's core and a stand-in for the
TCP socket, and runs them against a scripted FTPS server that can be told to
misbehave: a reply that comes late or never, a data connection that is never
taken, a connection that ends half way, a server that hangs up or that never
stops sending. See
[extras/pc-tests/README.md](extras/pc-tests/README.md). The same checks run
on GitHub for every push and pull request. They do not replace a run on the
board: the Opta's timing, its network stack and the watchdog are not part of
them.

## Notes of the Development

The folder [CODE REVIEW](CODE%20REVIEW/) holds plans, reviews and measurements from April 2026. They describe the library of that time, under its first name, ArduinoOPTA-FTPS, and are not kept up to date. The most useful ones today are the [serial monitor output guide](CODE%20REVIEW/SERIAL_MONITOR_OUTPUT_04152026.md) and the [web harness API reference](CODE%20REVIEW/WEB_HARNESS_API_REFERENCE_04152026.md).

## License

This repository uses the CC0 1.0 license. See [LICENSE](LICENSE).
