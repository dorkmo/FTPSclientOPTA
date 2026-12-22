# Changelog

All notable changes to this project will be documented in this file.

## [Unreleased]

### Fixed
Found by reading the code, and tested on a PC (the library with
`extras/pc-tests`, the web examples in a browser, with stand-ins for the network
and the library):
- `mkd()` reported success for a folder that was not made, when the server
  refused it with a text like "550 ... does not exist" (the parent folder is
  missing): the word "exist" alone was taken for "it is there already". Now
  only a plain "already exists" or "file exists" counts, and every other `550`
  is settled by a look at the folder.
- `discoverFingerprint()` sent an IP address as the TLS server name (SNI),
  which `connect()` has not done since 0.4.0.
- The two web examples: an empty password field wiped the stored password at
  the next action; the page went on showing "connected" after a call that had
  lost the session, and the next action failed instead of connecting again.
- The two web examples: when one of the settings was refused (a port out of
  range, a text that is too long), those before it were taken all the same, and
  the action ran with the mixture: it connected to the new host with the old
  port, or deleted a file on the old server. Now all of them are taken or none,
  the action does not run, and the reason stays on the page.
- The two web examples: when a request was refused as a whole (settings that are
  too long together) or got no answer, the page went on showing the outcome of
  the step before it, "Upload completed." for an upload that never ran. It says
  now that the request failed, and why. The sketch reads such a request to its
  end before it answers, as the connection is reset otherwise and the browser
  loses the reason (read in the core's sources; not tried on a board).
- The two web examples: an action that was refused before the library was called
  ("Connect first.") showed the error number of some earlier call. It is 0 now.
- The two web examples: a control character in the upload text made the status
  unreadable for the page, which stayed locked until the board was restarted. A
  request line that is too long is refused instead of cut.
- `WebFileManagerLiveTest`: a path that was too long was replaced by the "Remote
  Path" of the form, so that a delete removed that file. It is refused now.
- `WebFileManagerLiveTest`: the page showed "Configuration updated." after every
  file action, whatever had come of it. And the fixed address for a network
  without DHCP was not taken, as the network stack was still waiting for a lease
  (read in its source; not tried on a board).
- `WebFileManagerLiveTest`: the warning that the passcode is still the default
  compared with another text and never came.
- `FtpsSpikeTest` said that all steps had passed also when the upload had failed.

### Changed
- `README.md` describes version 0.4.0. Among other things it no longer asks
  for a wait of 60 seconds between two files.
- The comments of `setReconnectBetweenStores()` (the setting stays over a
  `connect()`) and `lastNsapiError()`, and the library's name in the first line
  of its files.

### Removed
- A file that a test run had left in `examples/PyftpdlibLiveTest/ftp_root/`.
  Git now ignores what that example's test server receives.

## [0.4.0] - 2026-12-20

### Fixed
These were found and tested on a PC: the library's sources with Mbed TLS and
Mbed's TLS socket as in the Opta's core, a stand-in TCP socket and, for the
two items about buffers, the Opta's LWIP stack with its settings. None of
them has been confirmed on a board yet.

Waits and the watchdog:
- A data connection that the server accepted and then never answered held
  `store()`, `retrieve()` and `list()` for 31 seconds with no progress pulse
  (15 s TLS handshake, 1 s close, 15 s reply). The handshake now runs in
  short steps with one 15 s limit and a pulse on every step, and so does every
  other wait in the library.
- The time limit of a reply was only looked at between one-byte reads that
  each waited up to 15 seconds, so a server that sent half a reply held the
  caller for up to 30 seconds. A reply now has one limit.
- The reply that ends an upload was given 5 seconds. A server that needed
  longer to write the file out had its upload reported as failed and the
  session closed. It now gets 15 seconds like every other reply.
- A server that closed the control connection was not noticed: the next
  command waited its full 15 seconds. A `421` was reported as the failure of
  the command at hand and the session was kept. Both now end the call at
  once with `ConnectionFailed`, close the session, and say which it was.
- A peer that sent TLS warning alerts one right after the other held a call
  for as long as it kept on, with no progress pulse, and it could do so
  before its certificate had been looked at: Mbed TLS passes over such a
  record and takes the next one without returning. In the test a 25 second
  stream of alerts held `connect()` for 46 seconds. The TLS layer is now
  handed one record's worth of input (18,437 bytes) per call, so every call
  comes back to the library and the time limits hold. For the same reason one
  look at the control connection now starts no further read once 10 ms have
  passed, however many bytes of a reply are waiting: a byte can be costly to
  read (a TLS record of its own, or records that are passed over in front of
  it), and 512 of them in one look were that many times longer without a
  progress pulse.

Uploads and downloads:
- After an upload whose last bytes filled the 1,072 byte TCP send buffer, the
  TLS closing message (close_notify) was tried once, found no room and was
  dropped. vsftpd answered such an upload with `426`; pyftpdlib never
  answered and kept an empty file. The message now waits up to 3 seconds for
  room. The affected sizes were those with a remainder of roughly 1,013 to
  1,051 bytes after division by 1,072.
- Downloads of more than about 2 KB could stall (6 to 27 seconds in the
  tests) or fail after 21 to 68 seconds on servers that send the `226` reply
  while the data is still on its way (pyftpdlib, Pure-FTPd). The Opta's Ethernet driver has five receive buffers
  for all connections; the unread reply kept some of them and frames of the
  data connection were dropped. The control connection is now read during
  the data phase. The reply does not count as data: the 15 seconds in which
  no byte of the file arrives run from the start of the download or from its
  last byte, whenever the reply comes.
- A download that filled the caller's buffer exactly was reported as too
  large. `bytesRead` was not reset to 0 on every failure.
- A download that ended without the TLS closing message was accepted as
  complete even when it was cut short. Its size is now compared with the
  server's `SIZE` answer.
- A transfer that failed after the server had accepted its command left the
  server's reply unread, and the next command took it for its own answer.
  The reply is now waited for (5 s) and shown in the error text; when it does
  not come, the session is closed.

Arguments and replies:
- A second `connect()` with a configuration that was refused wiped the stored
  fingerprint of the open session first. The configuration is now checked
  completely before anything is closed or changed.
- The check for an IP address as host was inverted. A host name was treated
  as an address: no SNI was sent for it, and with a root CA it was refused
  unless `tlsServerName` was set. An IP address was sent as SNI.
- `mkd()` of a folder that exists failed on servers that answer `550`
  without saying why (vsftpd). The folder is now looked for with `CWD`.
- A path too long for the command buffer closed the session; a path with a
  line break sent a second command to the server. Both are refused before
  anything is sent.
- A `PASV` reply without brackets was not understood.
- A second `1xx` mark during a transfer was taken for the reply that ends it.
  Marks are now passed over. They buy no time: the reply's limit holds for
  the marks and the waits between them together, and the progress hook is
  called for each mark.

Error codes:
- A TLS handshake that failed for any reason on the control connection was
  reported as `CertValidationFailed`, and a certificate that did not match
  the pin as `ControlTlsHandshakeFailed`. They are now the right way round.
- A data connection that failed its handshake was reported as
  `SessionReuseRequired`. That code is now only given when the server says so
  (`522`, or a reply that names session reuse).

### Changed
- Every socket is non-blocking once its TCP connection is up, and all waiting
  is done by the library with a progress pulse every few milliseconds. Three
  stretches inside Mbed stay out of its reach: the name lookup of a host
  given as a name (about 15 s when the DNS server does not answer), the TCP
  `connect()`, which blocks until the network stack gives up, and up to a
  second for closing a connection whose peer is silent (see README,
  "Watchdog and long operations").
- A data connection goes to the address the control connection reached. The
  host name is no longer looked up again for every transfer.
- `reconnect()` works with a root CA (`ImportedCert`) as well.
- `mkd()`, `size()`, `list()`, `dele()`, `rmd()` and `rename()` report trace
  phases (`mkd:send`, `list:read`, `rename:rnto` and so on).
- Error texts for a lost control connection now say what happened and during
  which command, for example `The server closed the control connection
  (SIZE).`

### Added
- `extras/pc-tests`: the library's sources built on a Linux PC with Mbed TLS
  2.25.0 and Mbed's TLS socket, a scripted FTPS server with faults, and 49
  regression checks. A new workflow runs them for every push and pull
  request.
- README, "What a failed call leaves behind": what `lastError()` and
  `ftpsIsSessionDead()` tell of the session after a failed call, and the two
  cases in which the helper is not a test for an open session (a call that
  is refused for its arguments leaves an open session open; `quit()` always
  ends it). The PC tests hold every failed step to it.

### Removed
- The copy of the control connection's TLS session that was kept for the data
  connections. It was never applied: Mbed TLS refuses
  `mbedtls_ssl_set_session()` before `mbedtls_ssl_setup()`, and Mbed's TLS
  socket runs that only inside `connect()`. Data connections do not reuse the
  session, as before.

## [0.3.0] - 2026-06-29

### Added
- New public API `FtpsClient::discoverFingerprint(host, port, tlsServerName,
  fingerprintOut, fingerprintOutSize, error, errorSize)`. Runs a one-shot
  TCP + banner + `AUTH TLS` + control-channel TLS handshake with cert
  validation deliberately disabled, captures the peer certificate's
  SHA-256 fingerprint via the existing transport
  `getPeerCertFingerprint()`, then closes. The returned 64-char uppercase
  hex string is intended to be presented to the operator for out-of-band
  verification and then pasted into the `fingerprint` field of a
  subsequent verified `FtpsServerConfig`.

  Trace phases emitted: `discover:tcp-open`, `discover:banner`,
  `discover:auth-tls`, `discover:tls-handshake`,
  `discover:extract-fingerprint`, `discover:done`.

  Powers the "Discover SHA-256 Fingerprint" button on the FTP settings
  page in SenaxTankAlarm server v2.0.70+.

## [0.2.4] - 2026-04-19

### Changed
- Removed `PortentaEthernet` from `library.properties` `depends` to satisfy
  Arduino Lint Library Manager index validation (`LP048`).

## [0.2.3] - 2026-04-18

### Added
- Added Arduino CI workflows for linting and Opta example compilation.
- Added a primary public header `src/FTPSclientOPTA.h` to match the library
  metadata name and satisfy Arduino Lint header-name guidance.

### Changed
- Updated Arduino Lint workflow configuration to disable Library Manager index
  enforcement in CI for this repository state.

## [0.2.2] - 2026-04-18

### Changed
- Decoupled FTPS release automation from external application project sources so
  FTPS releases are packaged and published independently.

## [0.2.1] - 2026-04-18

### Changed
- Bumped `library.properties` to `0.2.1` for the first Arduino Library Manager
  submission-ready tag after the FTPSclientOPTA rename.
- Updated README installation language to reflect current release/submission
  status instead of the earlier pre-release wording.
- Added maintainer email metadata for Library Manager compliance.
- Removed an accidental top-level `_orig.cpp` file from the repository root.
- Renamed library metadata `name` to `FTPSclientOPTA` for Arduino Library Manager
  naming compliance (3rd-party libraries must not start with `Arduino`).
- Updated release packaging workflow artifact and local library folder naming
  from `ArduinoOPTA-FTPS` to `FTPSclientOPTA`.

## [0.2.0] - 2026-04-18

### Added
- Web file manager hardening in `examples/WebFileManagerLiveTest`:
  safer placeholder FTPS defaults, non-default harness passcode, and
  boot self-test disabled by default for normal runs.
- Live WebFileManager validation pass on real Opta (`2026-04-18`) against
  local pyftpdlib FTPS: connect, remote list, upload, download, copy,
  move, delete, token-auth enforcement, bad-fingerprint rejection,
  bad-password rejection, and reconnect success after server restart.

### Changed
- Updated README to reflect current `WebFileManagerLiveTest` behavior on
  `arduino:mbed_opta` 4.5.0, including the temporary local-listing
  limitation due missing `<dirent.h>` in the shipped toolchain.

### Fixed
- **FTPS backup hang / watchdog reset on Arduino Opta (Mbed OS)**
  `MbedSecureSocketFtpsTransport::closeData()` and `closeControl()` previously
  routed through Mbed's synchronous `TLSSocketWrapper::close()` +
  `TCPSocket::close()` path, which does NOT honor `set_timeout()` or
  `set_blocking(false)` during the TLS `close_notify` + TCP `FIN` exchange.
  On some FTPS servers this blocked 60+ seconds, tripping the caller's
  watchdog and rebooting the device. The close path is now:

  1. Request abortive close on the underlying `TCPSocket` via
     `setsockopt(NSAPI_LINGER, {l_onoff=1, l_linger=0})`. On platforms
     that honor `SO_LINGER` this turns close into an immediate TCP RST
     instead of a FIN/ACK round-trip. The transport now traces
     `xport:linger-set` on success and
     `xport:linger-unsupported:<nsapi>` when the platform ignores it
     (Arduino Opta returns `-3002` `NSAPI_ERROR_UNSUPPORTED`).
  2. Flip the underlying `TCPSocket` to non-blocking with zero timeout
     as a safety net.
  3. Send TLS `close_notify` directly via
     `mbedtls_ssl_close_notify(tls->get_ssl_context())` so the FTPS
     server emits its final `226 Transfer complete` reply promptly
     without invoking Mbed's blocking close path.
  4. Tear the pair down in this order: **close the `TCPSocket` first,
     then `delete` the `TLSSocketWrapper`, then `delete` the
     `TCPSocket`.** The historical `delete tls` hang is avoided
     because the TCP layer is already in CLOSED state before the TLS
     destructor unwinds its BIO callbacks. Each step emits a trace
     (`xport:cleanup:tcp-close` / `tcp-closed` / `tls-delete` /
     `tls-deleted` / `tcp-delete` / `tcp-deleted`) so any future hang
     can be pinpointed.

  An earlier `FTPS_ABANDON_ON_CLOSE` macro (default `1`) deliberately
  leaked one TLSSocketWrapper per transfer to dodge the historical
  hang. With the reordered cleanup proven safe at runtime, the macro
  now defaults to `0` (full cleanup); the abandon code path is
  retained behind the macro for emergency fallback only.

  Live verification on an Arduino Opta (mbed_opta core 4.5.0):
  - Backup now returns `HTTP 200` in ~8-30 s (was hanging 60-90 s →
    watchdog reboot).
  - The `STOR` final-reply round-trip collapsed from ~15.4 s → ~370 ms
    because the server no longer waits for its own `close_notify`
    timeout before sending `226`.
  - Device remains alive across backup cycles; no watchdog resets.

- **Surface socket-pool exhaustion on data-channel failures.** When
  `socket.open()` or `socket.connect()` fails the transport now traces
  `xport:open-failed:<nsapi>` / `xport:connect-failed:<nsapi>` so the
  integrator can distinguish socket-pool exhaustion (`-3005`
  `NSAPI_ERROR_NO_SOCKET`) from transient network errors.

### Multi-file FTPS backup verified on Arduino Opta (2026-04-17)

Following the close-path fix above, multi-file backup runs to a pyftpdlib
FTPS server were proven end-to-end on real hardware: **8 files uploaded,
0 failed** in a single session. The library-side changes that made this
possible are already itemized in the Fixed section. One additional
integration-side observation surfaced during this work:

- On Arduino Opta the LWIP socket pool is hard-baked at 4 PCBs. The
  `MBED_CONF_LWIP_SOCKET_MAX` / `MBED_CONF_LWIP_TCP_SOCKET_MAX` macros
  in `variants/OPTA/mbed_config.h` cannot be raised because
  `libmbed.a` is shipped as a precompiled archive. Combined with the
  Opta's lack of `SO_LINGER` support (every close goes through
  `TIME_WAIT` for ~60 s), back-to-back FTPS file uploads need
  application-level pacing.

The matching application-side workarounds (release the listening server
socket during backup, wait for `TIME_WAIT` to drain between files) are
integrator concerns, not library concerns, and are described in the
integrating External App Server project documentation
(`ExternalAppRepo/CODE REVIEW/OPTA_LWIP_BACKUP_RECIPE_04172026.md`).

The earlier "first file succeeds, subsequent files fail with
`ConnectionFailed`" limitation is **resolved** at the library level. The
remaining application-visible cost is throughput: with the integrator
workarounds in place, an Opta backup of N files takes ~`N * 65` seconds
because each file must wait a full `TIME_WAIT` interval before opening
the next data socket.

### Added
- New `PyftpdlibLiveTest` example: end-to-end FTPS test against a bundled pyftpdlib server, including `gen_cert.py` and `ftps_server.py` scripts.
- New `WDMyCloudLiveTest` example: end-to-end FTPS test against a WD My Cloud NAS running My Cloud OS 5, with step-by-step NAS setup guide.

### Changed
- Updated README to reflect hardware-validated status (all 10 test steps pass on real Opta).
- Added static IP configuration option to BasicUpload, BasicDownload, and FileZillaLiveTest examples.
- Added trace callback to FileZillaLiveTest for diagnostic output and watchdog integration.
- Documented static IP and watchdog patterns in README Hardware Notes section.

## [0.1.1] - 2026-04-16

### Fixed
- Improved control-channel resilience in `FtpsClient` command/reply paths (`PASV`, `STOR`, `RETR`, `MKD`, `SIZE`): when command dispatch or reply read fails, the client now closes sockets and marks the session disconnected immediately instead of leaving stale connected state.
- Prevented follow-on transfer attempts from running against a dead FTPS control channel by failing fast with `ConnectionFailed` after control link loss.

## [0.1.0] - 2026-04-16

### Fixed
- Data and control socket lifecycle: `closeData()` and `closeControl()` now delete both the TLS wrapper and the underlying `TCPSocket`, preventing a hard fault on Mbed OS when a closed socket was reused for a subsequent transfer or reconnect.
- TLS close blocking: data and control TLS sockets are given a 3-second timeout before `close()` to prevent indefinite hangs during the TLS shutdown handshake.

### Changed
- Moved trace callback responsibility entirely to `FtpsClient`; removed transport-layer trace phases to keep diagnostic output clean and high-level.
- Cleaned up minor indentation inconsistencies in `FtpsClient.cpp`.

### Added
- Initial repository structure with design documents.
- Phase 0 transport spike plan.
- Library scaffolding (headers, types, transport interface).
- Serial monitor output guide for FTPS examples and Opta testing.
- First-pass FTPS implementation for Explicit TLS, protected passive upload, and protected passive download.
- `src/FtpsTrust.cpp` with fingerprint normalization/comparison and PEM validation helpers.
- `examples/FileZillaLiveTest/FileZillaLiveTest.ino` for first live Opta-to-FileZilla validation.
- `examples/WebHarnessLiveTest/WebHarnessLiveTest.ino` with a lightweight Opta-hosted LAN UI for FTPS config input, action triggering, and live status/log monitoring.
- `CODE REVIEW/WEB_HARNESS_API_REFERENCE_04152026.md` documenting harness auth flow, endpoint contracts, and ready-to-run PowerShell/cURL examples for scripted testing.
- `CODE REVIEW/APPLICATION_INTEGRATION_REQUIREMENTS_04152026.md` documenting the generic Arduino application integration requirements and the near-term library additions needed to support them.
- `CODE REVIEW/HARDWARE_AND_FOLLOWUP_CHECKLIST_04152026.md` consolidating the remaining hardware validation and post-validation update work.
- `FtpsClient::mkd()` and `FtpsClient::size()` for remote directory creation and remote size preflight.

### Changed
- Updated README status language to reflect scaffold-present, implementation-pending reality.
- Updated implementation note wording and findings status to align with current `IFtpsTransport` scaffold and diagnostics hooks.
- Updated implementation checklist semantics for existing examples and `quit()`-based cleanup expectations.
- Updated repository review transport interface signatures and file-path references to match current `src/transport/` scaffolding.
- Updated spike-plan sample text to use `MbedSecureSocketFtpsTransport` naming and current test directory path conventions.
- Tightened `FtpsServerConfig` to the currently supported v1 surface by removing unsupported public security and passive-mode toggles.
- Replaced scaffold `FtpsClient` behavior with an initial Explicit FTPS implementation using `TCPSocket` and `TLSSocketWrapper`.
- Wired transport diagnostics to expose peer certificate fingerprints and TLS error codes.
- Converted the upload/download examples from scaffold messaging to working FTPS examples with structured serial diagnostics.
- Updated the README and serial monitor guide to describe the implemented state and the new FileZilla live-test path.
- Hardened `FtpsClient` command/transfer reliability with truncation checks, would-block-aware I/O retries, PASV parser range validation, and control-reply draining on transfer-failure paths.
- Changed `FtpsClient` connection config handling to use owned internal string storage instead of shallow pointer copies from caller-owned buffers.
- Added stricter FTPS security behavior in `connect()`: non-zero port requirement, explicit trust-mode validation, and fail-closed enforcement for `validateServerCert`.
- Improved TLS failure mapping for data-channel setup to surface `SessionReuseRequired` when the data handshake fails with `NSAPI_ERROR_AUTH_FAILURE`.
- Updated example sketches to report `quit()` status using `lastError()` consistently.
- Updated README trust-model wording to reflect required certificate validation in the current build.
- Strengthened `ftpsTrustValidatePem()` by adding Mbed TLS X.509 parsing so malformed PEM content is rejected before handshake time.
- Added best-effort TLS session reuse hinting in `MbedSecureSocketFtpsTransport` by caching the control-channel TLS session and applying it to data-channel handshakes when available.
- Reduced transport heap churn by reusing allocated `TCPSocket` instances across reconnects/transfers instead of deleting and reallocating on every close.
- Added an Mbed TLS 3.x compatibility guard for peer-certificate fingerprint extraction paths.
- Enhanced `WebHarnessLiveTest` to use POST for config updates, add a lightweight passcode/token auth gate for protected routes, and expose a downloadable text report endpoint for run logs and status snapshots.
- Updated the implementation checklist and README to track near-term integration requirements for nested remote path creation, remote size preflight, and conditional follow-up work around keepalives, watchdog hooks, and streaming transfers.
- Refactored `FtpsClient` arg-based FTP command handling so `USER`, `PASS`, `STOR`, `RETR`, `MKD`, and `SIZE` share command-formatting and dispatch logic.
- Extended `examples/FileZillaLiveTest/FileZillaLiveTest.ino` to exercise `mkd()` and `size()` alongside upload and download flows.
