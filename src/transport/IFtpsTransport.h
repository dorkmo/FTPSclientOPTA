// ArduinoOPTA-FTPS - Explicit FTPS client library for Arduino Opta
// SPDX-License-Identifier: CC0-1.0

#ifndef IFTPS_TRANSPORT_H
#define IFTPS_TRANSPORT_H

#include <stdint.h>
#include <stddef.h>

enum class FtpTlsSecurityMode : uint8_t {
  Plain = 0,
  ExplicitTls = 1,
  ImplicitTls = 2,
};

struct FtpEndpoint {
  const char *host;
  uint16_t port;
};

struct FtpTlsConfig {
  FtpTlsSecurityMode securityMode = FtpTlsSecurityMode::ExplicitTls;
  const char *serverName = nullptr;
  const char *pinnedFingerprint = nullptr;
  const char *rootCaPem = nullptr;
  bool validateServerCert = true;
};

typedef void (*FtpsTraceCallback)(const char *phase);

// Why the last TLS handshake of a transport failed.
enum class FtpTlsFailure : uint8_t {
  None = 0,
  Handshake = 1,  // refused or broken off by either side
  Timeout = 2,    // not finished within the handshake's time limit
  Trust = 3,      // the certificate did not pass the pin or the CA check
};

// Invokes the hook set with setFtpsClientProgressHook() (FtpsClient.h), if
// any. The client and its transports call it from every wait loop, so that a
// sketch can service its watchdog while a call is in progress.
void ftpsProgressPulse();

// The pause between two tries of a wait loop, by how long the loop has waited
// since something last moved: 1 ms for the first 100 ms, so that an answer
// that is on its way costs no time, then 5 ms.
inline uint32_t ftpsPollPauseMs(unsigned long waitedMs) {
  return (waitedMs < 100UL) ? 1U : 5U;
}

// Optional global hook invoked at key points inside transport implementations
// (connectSocket, TLS handshake, etc.) to aid diagnostics of hangs that are
// below the FtpsClient tracePhase granularity. Default is nullptr (no-op).
void setFtpsTransportTraceHook(FtpsTraceCallback hook);
void ftpsTransportTrace(const char *phase);

class IFtpsTransport {
public:
  virtual ~IFtpsTransport() = default;

  virtual bool connectControl(const FtpEndpoint &ep, const FtpTlsConfig &tls, char *error, size_t errorSize) = 0;
  virtual bool upgradeControlToTls(const FtpTlsConfig &tls, char *error, size_t errorSize) = 0;

  // The four read/write calls never wait. They return the number of bytes
  // moved, NSAPI_ERROR_WOULD_BLOCK when nothing can be moved right now, 0 from
  // a read when the peer has closed the connection, and another value below
  // zero on an error. All waiting, with its time limit and its progress
  // pulses, is done by the caller.
  virtual int ctrlRead(uint8_t *buf, size_t len) = 0;
  virtual int ctrlWrite(const uint8_t *buf, size_t len) = 0;
  virtual bool ctrlConnected() = 0;

  virtual bool openProtectedDataChannel(const FtpEndpoint &ep, const FtpTlsConfig &tls, char *error, size_t errorSize) = 0;

    // Split-phase data-channel helpers.
    // RFC 4217 §9 requires that the transfer command (STOR/RETR) is sent over
    // the control channel *before* the data-channel TLS handshake begins.
    // openDataChannel() opens the TCP connection only; upgradeDataToTls()
    // performs the TLS handshake afterwards (once the server has accepted the
    // transfer command and is ready to negotiate TLS on its side).
    virtual bool openDataChannel(const FtpEndpoint &ep, char *error, size_t errorSize) = 0;
    virtual bool upgradeDataToTls(const FtpTlsConfig &tls, char *error, size_t errorSize) = 0;

  virtual int dataRead(uint8_t *buf, size_t len) = 0;
  virtual int dataWrite(const uint8_t *buf, size_t len) = 0;
  virtual bool dataConnected() = 0;
  virtual void closeData() = 0;
  // Close the data channel after an upload. The TLS closing message
  // (close_notify) gets up to waitMs to find room in the send buffer before
  // the connection is closed; closeData() tries once and gives up.
  virtual void closeDataAfterWrite(uint32_t waitMs) { (void)waitMs; closeData(); }
  // After dataRead() returned 0 and before closeData(): true when the peer
  // ended the stream with the TLS closing message, false when the connection
  // just ended. Transports that cannot tell return true.
  virtual bool dataEndedCleanly() { return true; }

  virtual void closeAll() = 0;

  virtual bool getPeerCertFingerprint(char *out, size_t outLen) { (void)out; (void)outLen; return false; }
  virtual int getLastTlsError() { return 0; }
  // What made the last TLS handshake fail (control or data channel).
  virtual FtpTlsFailure getLastTlsFailure() { return FtpTlsFailure::None; }
  // Most-recent NSAPI socket-layer error code (e.g. -3005 NSAPI_ERROR_NO_SOCKET
  // for LWIP pool exhaustion). 0 if none. Distinct from getLastTlsError(),
  // which returns the most recent TLS-layer (mbedtls or NSAPI auth) error.
  // Default 0 for transports that do not track this.
  virtual int getLastNsapiError() { return 0; }
};

#endif // IFTPS_TRANSPORT_H
