// ArduinoOPTA-FTPS - Explicit FTPS client library for Arduino Opta
// SPDX-License-Identifier: CC0-1.0

#ifndef FTPS_ERRORS_H
#define FTPS_ERRORS_H

enum class FtpsError {
  None = 0,
  NetworkNotInitialized,
  BannerReadFailed,
  PbszRejected,
  ProtPRejected,
  TypeRejected,
  PasvParseFailed,
  DataConnectionFailed,
  QuitFailed,
  AuthTlsRejected,
  ControlTlsHandshakeFailed,
  CertValidationFailed,
  DataTlsHandshakeFailed,
  SessionReuseRequired,
  LoginRejected,
  TransferFailed,
  FinalReplyFailed,
  PassiveModeRejected,
  ConnectionFailed,
  DirectoryCreateFailed,
  SizeQueryFailed,
  ListFailed,
  DeleteFailed,
  RenameFailed,
  DirectoryRemoveFailed,
};

// Common NSAPI error codes surfaced by Mbed/LWIP on Opta.
// Kept here so application retry policy can avoid magic numbers.
static constexpr int kFtpsNsapiNoSocket = -3005;

/// Says what to do after a call that returned false. Pass lastError().
///
/// false: the session is open and in step. The next command gets its own
///        reply.
/// true:  call connect() or reconnect() before the next command. The library
///        closed the session during the call, or no session was open.
///
/// It is a rule for a call that failed, not a test for an open session:
///  - A call that is refused for its arguments before it does anything
///    (connect() for its configuration, discoverFingerprint() for a missing
///    host, port or output buffer, begin() without a network) reports a code
///    of this list and changes nothing, so a session that was open before
///    the call is still open after it. Treating that session as closed is
///    safe: connect() and reconnect() end it before they start the new one.
///  - quit() returns nothing and always ends the session. When it sent a
///    QUIT, lastError() is None or QuitFailed after it, and neither is in
///    this list.
inline bool ftpsIsSessionDead(FtpsError err) {
  switch (err) {
    case FtpsError::ConnectionFailed:
    case FtpsError::NetworkNotInitialized:
    case FtpsError::BannerReadFailed:
    case FtpsError::AuthTlsRejected:
    case FtpsError::ControlTlsHandshakeFailed:
    case FtpsError::CertValidationFailed:
    case FtpsError::LoginRejected:
    case FtpsError::PbszRejected:
    case FtpsError::ProtPRejected:
    case FtpsError::TypeRejected:
      return true;
    default:
      return false;
  }
}

/// Returns true when a transfer failure is likely transient and safe to retry
/// without declaring the whole FTPS session dead.
///
/// Pass lastNsapiError() as nsapiCode. If nsapiCode is 0 (unavailable), this
/// function is permissive for DataConnectionFailed.
inline bool ftpsIsTransferRetriable(FtpsError err, int nsapiCode) {
  if (err == FtpsError::DataConnectionFailed) {
    return nsapiCode == 0 || nsapiCode == kFtpsNsapiNoSocket;
  }
  if (err == FtpsError::DataTlsHandshakeFailed) {
    return true;
  }
  return false;
}

#endif // FTPS_ERRORS_H
