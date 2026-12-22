// FTPSclientOPTA - Explicit FTPS client library for Arduino Opta
// SPDX-License-Identifier: CC0-1.0
//
// Explicit FTPS client for Arduino Opta.

#ifndef FTPS_CLIENT_H
#define FTPS_CLIENT_H

#include "transport/IFtpsTransport.h"
#include "FtpsTypes.h"
#include "FtpsErrors.h"

#include <stddef.h>

class NetworkInterface;
struct FtpsReplyReader;

// Optional hook invoked during internal FTPS I/O wait loops.
// Sketches can set this to service watchdogs while transfers are active.
//
// Every wait inside the library has a time limit and calls the hook at
// least every few milliseconds while it waits, so a call cannot stay silent
// for long and cannot wait for ever. A server cannot stretch a limit by
// keeping the library busy either: replies that are passed over buy no time,
// and the TLS layer is handed one record's worth of input per call.
//
// Three stretches are inside Mbed and out of the library's reach. Nothing of
// the sketch runs during them, the hook included, so a sketch with a watchdog
// has to cover them on its own (see the README):
//  - The name lookup at the start of connect() and discoverFingerprint(),
//    when the host is given as a name. Mbed's resolver waits for the DNS
//    server inside the call: with the Opta core's settings three tries of
//    5 s, so about 15 s when no answer comes. A host given as an IP address
//    is not looked up.
//  - The TCP connect of the control connection and of each data connection.
//    Mbed's connect() blocks until the network stack gives up: about 18 s for
//    a host that does not answer, about 31 s when not even ARP is answered.
//  - Closing a connection whose peer has gone silent: up to one second.
typedef void (*FtpsProgressCallback)();
void setFtpsClientProgressHook(FtpsProgressCallback hook);

/// Arduino-style FTPS client.
/// Owns its transport internally; callers only interact with this class.
class FtpsClient {
public:
  FtpsClient();
  ~FtpsClient();

  // Non-copyable — owns transport resources.
  FtpsClient(const FtpsClient &) = delete;
  FtpsClient &operator=(const FtpsClient &) = delete;

  /// Initialize the transport layer with a Mbed NetworkInterface.
  /// Call once before connect().  Returns false on failure.
  bool begin(NetworkInterface *network, char *error, size_t errorSize);

  /// Connect to the FTPS server described by config.
  ///
  /// The configuration is checked first. One that is refused changes
  /// nothing: a session that is open stays open, and the stored
  /// configuration stays. lastError() is then ConnectionFailed, LoginRejected
  /// or CertValidationFailed, the codes of a connect() that failed on the
  /// way, so ftpsIsSessionDead() answers true for it all the same. With a
  /// configuration that is good the session that is open is ended first, and
  /// when the call then fails no session is open.
  bool connect(const FtpsServerConfig &config, char *error, size_t errorSize);

  /// Register an optional trace callback for diagnostic phase updates.
  void setTraceCallback(FtpsTraceCallback callback);

  /// Return the last internal phase reached by the client.
  const char *lastPhase() const;

  /// Create a remote directory via MKD.
  bool mkd(const char *remoteDir, char *error, size_t errorSize);

  /// Query the remote file size via SIZE.
  bool size(const char *remotePath, size_t &remoteBytes,
            char *error, size_t errorSize);

  /// List a remote directory (MLSD preferred, LIST fallback) into listingText.
  bool list(const char *remotePath,
            char *listingText,
            size_t listingTextSize,
            size_t &bytesRead,
            char *error,
            size_t errorSize);

  /// Delete a remote file via DELE.
  bool dele(const char *remotePath, char *error, size_t errorSize);

  /// Remove a remote directory via RMD.
  bool rmd(const char *remoteDir, char *error, size_t errorSize);

  /// Rename or move a remote path via RNFR/RNTO.
  bool rename(const char *fromPath,
              const char *toPath,
              char *error,
              size_t errorSize);

  /// Upload data to remotePath via STOR.
  bool store(const char *remotePath, const uint8_t *data, size_t length,
             char *error, size_t errorSize);

  /// Download remotePath via RETR into buffer.
  bool retrieve(const char *remotePath, uint8_t *buffer, size_t bufferSize,
                size_t &bytesRead, char *error, size_t errorSize);

  /// Diagnostic: Test if control connection is still alive (sends NOOP).
  /// Returns true when the server answers 200. false with ConnectionFailed:
  /// no session is open, or the NOOP was not answered (the connection is
  /// lost, the server said 421, or 15 s passed without a reply) and the
  /// session has been closed. false with TransferFailed: the server refused
  /// the NOOP, and the session stays open.
  bool isControlAlive(char *error, size_t errorSize);

  /// Send QUIT when a session is open, and close all sockets in any case:
  /// no session is open afterwards, whatever the server answered.
  ///
  /// lastError() then tells how the QUIT went: None for a 221, QuitFailed
  /// for any other reply or none. With no session open nothing is sent and
  /// lastError() is not changed (before begin() it is set to None).
  /// ftpsIsSessionDead() is not a question for after quit(): it answers
  /// false for None and for QuitFailed, and the session is closed.
  void quit();

  /// Probe an FTPS server just far enough (TCP + banner + AUTH TLS +
  /// control-channel TLS handshake) to capture the peer certificate's
  /// SHA-256 fingerprint, then close the connection. Cert validation is
  /// intentionally skipped so this works before the operator has trusted
  /// anything. Use the returned 64-hex-char string to populate the
  /// `fingerprint` field of a subsequent verified FtpsServerConfig.
  ///
  /// A session that is open is ended by this call, also when it succeeds:
  /// call connect() afterwards. Only a call that is refused for its
  /// arguments (no host, port 0, an output buffer of less than 65 bytes)
  /// leaves the session as it was.
  ///
  /// Requires begin() to have been called first. `tlsServerName` is
  /// optional — if null/empty, falls back to `host`. On success, writes
  /// a NUL-terminated uppercase hex string to `fingerprintOut` (no
  /// colons); `fingerprintOutSize` must be at least 65.
  bool discoverFingerprint(const char *host,
                           uint16_t port,
                           const char *tlsServerName,
                           char *fingerprintOut,
                           size_t fingerprintOutSize,
                           char *error,
                           size_t errorSize);

  /// Force-close all sockets (no QUIT) and re-run the connect/login/AUTH TLS
  /// flow using the cached configuration. Use this between large transfers
  /// to work around Mbed-OS socket teardown issues that can leave the control
  /// channel in a zombie state. Returns false if reconnect fails.
  /// Works in both trust modes.
  bool reconnect(char *error, size_t errorSize);

  /// Opt-in: when set true, store() will automatically call reconnect()
  /// before each upload after the first. Default is false (one session for
  /// all uploads). The setting stays until it is changed: connect() does not
  /// reset it.
  void setReconnectBetweenStores(bool enabled);

  /// Return the error code of the last call that sets one. Every call that
  /// returns bool does (None when it succeeded), and quit() does when it
  /// sent a QUIT. After a call that returned false, ftpsIsSessionDead()
  /// tells from this code whether to go on with the session (FtpsErrors.h).
  FtpsError lastError() const;

  /// Return the most recent NSAPI socket-layer error code (e.g. -3005
  /// NSAPI_ERROR_NO_SOCKET for LWIP pool exhaustion, -3008
  /// NSAPI_ERROR_CONNECTION_TIMEOUT). Returns 0 if no socket-layer
  /// failure has been recorded since the last successful socket op.
  /// Useful for application-level retry policy: a DataConnectionFailed
  /// caused by -3005 can pass on a second try once a socket is free again.
  /// A server that is slow to close holds one for up to 20 s, so try again
  /// after 25 s. -3008/-3001 generally do not pass on a second try.
  int lastNsapiError() const;

private:
  static constexpr size_t kMaxHostLen = 128;
  static constexpr size_t kMaxUserLen = 96;
  static constexpr size_t kMaxPasswordLen = 128;
  static constexpr size_t kMaxTlsServerNameLen = 128;
  static constexpr size_t kMaxRootCaPemLen = 4096 + 1;

  IFtpsTransport *_transport = nullptr;
  FtpsServerConfig _activeConfig = {};
  char _activeHost[kMaxHostLen] = {};
  char _activeUser[kMaxUserLen] = {};
  char _activePassword[kMaxPasswordLen] = {};
  char _activeTlsServerName[kMaxTlsServerNameLen] = {};
  char _activeRootCaPem[kMaxRootCaPemLen] = {};
  char _normalizedFingerprint[65] = {};
  bool _connected = false;
  bool _reconnectBetweenStores = false;
  uint32_t _storesSinceConnect = 0;
  FtpsError _lastError = FtpsError::None;
  FtpsTraceCallback _traceCallback = nullptr;
  const char *_lastPhase = "idle";

  void tracePhase(const char *phase);
  bool failAndDisconnect(FtpsError code,
                         char *error,
                         size_t errorSize,
                         const char *message);
  bool failLostControl(int replyResult,
                       const char *reply,
                       const char *during,
                       char *error,
                       size_t errorSize);
  bool failTransfer(FtpsError code,
                    const char *message,
                    FtpsReplyReader &reader,
                    int knownReply,
                    char *error,
                    size_t errorSize);
  bool failDataTls(FtpsReplyReader &reader, char *error, size_t errorSize);
  int probeDirectory(const char *remoteDir, char *error, size_t errorSize);
};

#endif // FTPS_CLIENT_H
