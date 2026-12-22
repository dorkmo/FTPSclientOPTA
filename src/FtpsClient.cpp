// FTPSclientOPTA - Explicit FTPS client library for Arduino Opta
// SPDX-License-Identifier: CC0-1.0
//
// Explicit FTPS client implementation.

#include <Arduino.h>

#include "FtpsClient.h"
#include "FtpsTrust.h"
#include "transport/IFtpsTransport.h"
#include "transport/MbedSecureSocketFtpsTransport.h"

#include "netsocket/nsapi_types.h"
#include "netsocket/SocketAddress.h"

#include <ctype.h>
#include <new>
#include <stdio.h>
#include <string.h>

static FtpsProgressCallback g_ftpsProgressHook = nullptr;

void setFtpsClientProgressHook(FtpsProgressCallback hook) {
  g_ftpsProgressHook = hook;
}

void ftpsProgressPulse() {
  if (g_ftpsProgressHook != nullptr) {
    g_ftpsProgressHook();
  }
}

// A control-channel reply being put together from what has arrived so far.
// FtpsClient.h only names this type.
struct FtpsReplyReader {
  char *buf;
  size_t bufLen;
  size_t pos;
  int multiCode;
};

namespace {

// How long the server gets to answer a command, and to send the reply that
// ends a transfer once the data connection is closed.
static const uint32_t FTPS_REPLY_TIMEOUT_MS = 15000;
// How long a transfer may stand still, with no byte written or read.
static const uint32_t FTPS_DATA_IO_TIMEOUT_MS = 15000;
// After a transfer was given up: how long the reply that ends it is waited
// for before the session is closed.
static const uint32_t FTPS_ABANDONED_REPLY_TIMEOUT_MS = 5000;
// After an upload: how long the TLS closing message may wait for room in the
// TCP send buffer before the data connection is closed without it.
static const uint32_t FTPS_CLOSE_NOTIFY_WAIT_MS = 3000;
// Every wait in this file is a loop that tries, calls the progress hook and
// pauses for ftpsPollPauseMs(). The transport never waits by itself, so each
// wait has exactly one time limit.
// Diagnostic: some targets reset while reading final STOR control reply after
// successful data-channel close. Reconnect-per-file callers can safely skip it.
static const bool FTPS_SKIP_STORE_FINAL_REPLY_DIAG = false;
static const size_t FTPS_REPLY_BUFFER_SIZE = 256;
static const size_t FTPS_COMMAND_BUFFER_SIZE = 192;
static const size_t FTPS_MAX_PEM_SIZE = 4096;
// Bytes of a reply taken in per turn of a wait loop, so that the loop's time
// limit is looked at even while a server keeps sending.
static const size_t FTPS_REPLY_BYTES_PER_POLL = 512;
// And the time that one turn may go on taking them in. A byte is not always
// cheap: the TLS layer may have to work through a whole record, or through
// records that it passes over by itself, before it has the next one. Counted
// in bytes alone, a turn could then take 512 times as long as one such read.
static const unsigned long FTPS_REPLY_POLL_BUDGET_MS = 10;

// What the reply readers return besides a reply code (100 to 599).
static const int FTPS_REPLY_PENDING = 0;    // ftpPollReply() only: no whole reply yet
static const int FTPS_REPLY_TIMEOUT = -1;   // no whole reply within the time limit
static const int FTPS_REPLY_CLOSED = -2;    // the server closed the control connection
static const int FTPS_REPLY_IO_ERROR = -3;  // the connection failed, or a command could not be sent
static const int FTPS_REPLY_GOODBYE = -4;   // reply 421: the server ends the session; its text is in the buffer

bool hasValue(const char *value) {
  return value != nullptr && value[0] != '\0';
}

bool copyStringToBuffer(const char *input,
                        char *output,
                        size_t outputSize) {
  if (output == nullptr || outputSize == 0) {
    return false;
  }

  if (!hasValue(input)) {
    output[0] = '\0';
    return false;
  }

  int copiedLen = snprintf(output, outputSize, "%s", input);
  if (copiedLen <= 0 || static_cast<size_t>(copiedLen) >= outputSize) {
    output[0] = '\0';
    return false;
  }

  return true;
}

void clearError(char *error, size_t errorSize) {
  if (error != nullptr && errorSize > 0) {
    error[0] = '\0';
  }
}

bool failWith(FtpsError &lastError, FtpsError code,
              char *error, size_t errorSize,
              const char *message) {
  lastError = code;
  if (error != nullptr && errorSize > 0 && message != error) {
    snprintf(error, errorSize, "%s", message);
  }
  return false;
}

bool isIpLiteral(const char *value) {
  if (!hasValue(value)) {
    return false;
  }

  // set_ip_address() returns true when the text is an IPv4 or IPv6 address.
  SocketAddress address;
  return address.set_ip_address(value);
}

// True when the text holds no control character. A line break in a path, a
// user name or a password would end the command and start a second one.
bool hasNoControlChars(const char *value) {
  for (const unsigned char *cursor = reinterpret_cast<const unsigned char *>(value);
       *cursor != '\0';
       ++cursor) {
    if (*cursor < 0x20U || *cursor == 0x7FU) {
      return false;
    }
  }
  return true;
}

// Checks a path before anything is sent, so that a path that cannot be sent
// fails the call and leaves the session as it is. `what` names the parameter
// in the reason.
bool checkPathArg(const char *verb,
                  const char *path,
                  const char *what,
                  char *reason,
                  size_t reasonSize) {
  // The command buffer holds the verb, a space, the path and the terminator.
  size_t maxLen = FTPS_COMMAND_BUFFER_SIZE - strlen(verb) - 2U;
  size_t pathLen = strlen(path);
  if (pathLen > maxLen) {
    snprintf(reason,
             reasonSize,
             "%s is too long for %s (%lu characters, at most %lu).",
             what,
             verb,
             static_cast<unsigned long>(pathLen),
             static_cast<unsigned long>(maxLen));
    return false;
  }

  if (!hasNoControlChars(path)) {
    snprintf(reason, reasonSize, "%s contains a control character.", what);
    return false;
  }

  return true;
}

bool writeAll(IFtpsTransport &transport,
              bool dataChannel,
              const uint8_t *data,
              size_t length) {
  unsigned long lastProgress = millis();
  size_t offset = 0;
  while (offset < length) {
    // After NSAPI_ERROR_WOULD_BLOCK the same bytes are offered again: the TLS
    // layer may hold a record of them that it has not sent in full yet.
    int written = dataChannel
        ? transport.dataWrite(data + offset, length - offset)
        : transport.ctrlWrite(data + offset, length - offset);

    if (written == NSAPI_ERROR_WOULD_BLOCK) {
      ftpsProgressPulse();
      unsigned long waited = millis() - lastProgress;
      if (waited >= FTPS_DATA_IO_TIMEOUT_MS) {
        return false;
      }
      delay(ftpsPollPauseMs(waited));
      continue;
    }

    if (written <= 0) {
      return false;
    }

    lastProgress = millis();
    offset += static_cast<size_t>(written);
    ftpsProgressPulse();
  }
  return true;
}

bool formatCommandWithArg(const char *verb,
                          const char *argument,
                          char *command,
                          size_t commandSize,
                          char *error,
                          size_t errorSize) {
  int commandLen = snprintf(command, commandSize, "%s %s", verb, argument);
  if (commandLen <= 0 || static_cast<size_t>(commandLen) >= commandSize) {
    if (error != nullptr && errorSize > 0) {
      snprintf(error, errorSize, "%s command is too long.", verb);
    }
    return false;
  }
  return true;
}

// Forward declaration — ftpSendCommand is defined below but called by
// ftpSendCommandWithArg.
int ftpSendCommand(IFtpsTransport &transport,
                   const char *command,
                   char *buf,
                   size_t bufLen);

int ftpSendCommandWithArg(IFtpsTransport &transport,
                          const char *verb,
                          const char *argument,
                          char *reply,
                          size_t replySize,
                          char *error,
                          size_t errorSize) {
  char command[FTPS_COMMAND_BUFFER_SIZE] = {};
  if (!formatCommandWithArg(verb,
                            argument,
                            command,
                            sizeof(command),
                            error,
                            errorSize)) {
    if (reply != nullptr && replySize > 0) {
      snprintf(reply,
               replySize,
               "%s",
               hasValue(error) ? error : "FTP command is too long.");
    }
    return FTPS_REPLY_IO_ERROR;
  }

  return ftpSendCommand(transport, command, reply, replySize);
}

bool containsIgnoreCase(const char *haystack, const char *needle) {
  if (!hasValue(haystack) || !hasValue(needle)) {
    return false;
  }

  size_t needleLen = strlen(needle);
  for (size_t start = 0; haystack[start] != '\0'; ++start) {
    size_t matched = 0;
    while (matched < needleLen && haystack[start + matched] != '\0') {
      char hay = static_cast<char>(tolower(
          static_cast<unsigned char>(haystack[start + matched])));
      char nee = static_cast<char>(tolower(
          static_cast<unsigned char>(needle[matched])));
      if (hay != nee) {
        break;
      }
      ++matched;
    }

    if (matched == needleLen) {
      return true;
    }
  }

  return false;
}

// True when the text of a 550 says plainly that the path is there already. The
// word alone does not: a server that misses the parent folder says "does not
// exist". What is not plain here is settled by a look at the folder itself.
bool ftpReplyLooksLikeExistingPath(const char *reply) {
  return containsIgnoreCase(reply, "already exists") ||
         containsIgnoreCase(reply, "file exists") ||
         containsIgnoreCase(reply, "directory exists") ||
         containsIgnoreCase(reply, "folder exists");
}

bool parseSizeReplyBytes(const char *reply, size_t &remoteBytes) {
  remoteBytes = 0;
  if (!hasValue(reply)) {
    return false;
  }

  const char *cursor = reply;
  if (isdigit(static_cast<unsigned char>(cursor[0])) &&
      isdigit(static_cast<unsigned char>(cursor[1])) &&
      isdigit(static_cast<unsigned char>(cursor[2]))) {
    cursor += 3;
  }

  while (*cursor == ' ' || *cursor == '\t') {
    ++cursor;
  }

  if (!isdigit(static_cast<unsigned char>(*cursor))) {
    return false;
  }

  size_t parsed = 0;
  const size_t kMaxSize = static_cast<size_t>(-1);
  while (isdigit(static_cast<unsigned char>(*cursor))) {
    unsigned int digit = static_cast<unsigned int>(*cursor - '0');
    if (parsed > (kMaxSize - digit) / 10U) {
      return false;
    }
    parsed = (parsed * 10U) + digit;
    ++cursor;
  }

  while (*cursor == ' ' || *cursor == '\t') {
    ++cursor;
  }

  if (*cursor != '\0') {
    return false;
  }

  remoteBytes = parsed;
  return true;
}

void ftpReplyReaderInit(FtpsReplyReader &reader, char *buf, size_t bufLen) {
  reader.buf = buf;
  reader.bufLen = bufLen;
  reader.pos = 0;
  reader.multiCode = -1;
  if (bufLen > 0) {
    buf[0] = '\0';
  }
}

// Takes in what has arrived on the control connection, without waiting.
// Returns the reply code once a whole reply is there (its last line is then
// in the reader's buffer), FTPS_REPLY_PENDING while more has to come, and a
// value below zero when no reply can come any more.
//
// It gives way with FTPS_REPLY_PENDING after FTPS_REPLY_BYTES_PER_POLL bytes
// or FTPS_REPLY_POLL_BUDGET_MS, whichever comes first, also when more is
// there: the caller's loop then looks at its clock, calls the progress hook
// and comes back. So the longest that a caller is away from its clock is
// that time and one read on top.
int ftpPollReply(IFtpsTransport &transport, FtpsReplyReader &reader) {
  unsigned long start = millis();
  for (size_t taken = 0; taken < FTPS_REPLY_BYTES_PER_POLL; ++taken) {
    if (taken > 0 && millis() - start >= FTPS_REPLY_POLL_BUDGET_MS) {
      return FTPS_REPLY_PENDING;
    }

    uint8_t ch = 0;
    int readResult = transport.ctrlRead(&ch, 1);
    if (readResult == NSAPI_ERROR_WOULD_BLOCK) {
      return FTPS_REPLY_PENDING;
    }

    if (readResult <= 0) {
      // A read of 0 means the server has closed the control connection.
      // Nothing more will arrive, so there is nothing to wait for.
      reader.buf[reader.pos] = '\0';
      return (readResult == 0) ? FTPS_REPLY_CLOSED : FTPS_REPLY_IO_ERROR;
    }

    if (ch == '\r') {
      continue;
    }

    if (ch == '\n') {
      char *buf = reader.buf;
      size_t pos = reader.pos;
      buf[pos] = '\0';
      reader.pos = 0;
      if (pos >= 3 && isdigit(static_cast<unsigned char>(buf[0])) &&
          isdigit(static_cast<unsigned char>(buf[1])) &&
          isdigit(static_cast<unsigned char>(buf[2]))) {
        int code = (buf[0] - '0') * 100 + (buf[1] - '0') * 10 + (buf[2] - '0');
        if (pos > 3 && buf[3] == '-') {
          reader.multiCode = code;
          continue;
        }

        if (reader.multiCode == -1 || code == reader.multiCode) {
          reader.multiCode = -1;
          // 421: the server ends the session (idle time over, shutting down).
          return (code == 421) ? FTPS_REPLY_GOODBYE : code;
        }
      }
      continue;
    }

    if (reader.pos < reader.bufLen - 1U) {
      reader.buf[reader.pos++] = static_cast<char>(ch);
    }
  }

  return FTPS_REPLY_PENDING;
}

// Waits for a whole reply, for at most timeoutMs in all.
int ftpWaitReply(IFtpsTransport &transport,
                 FtpsReplyReader &reader,
                 uint32_t timeoutMs) {
  unsigned long start = millis();
  for (;;) {
    int result = ftpPollReply(transport, reader);
    if (result != FTPS_REPLY_PENDING) {
      return result;
    }

    unsigned long waited = millis() - start;
    if (waited >= timeoutMs) {
      reader.buf[reader.pos] = '\0';
      return FTPS_REPLY_TIMEOUT;
    }

    ftpsProgressPulse();
    delay(ftpsPollPauseMs(waited));
  }
}

// Waits for the reply that ends a transfer, for at most timeoutMs in all. A
// further 1xx mark is not that reply and is passed over.
//
// A mark buys no time: the limit holds for the marks and the waits between
// them together. ftpWaitReply() looks at the clock and calls the progress
// hook only while it has no whole reply, so a server that sends one mark
// right after the other would keep both from happening for as long as it
// goes on. That is why both are done here for every mark that is passed over.
int ftpWaitFinalReply(IFtpsTransport &transport,
                      FtpsReplyReader &reader,
                      uint32_t timeoutMs) {
  unsigned long start = millis();
  for (;;) {
    unsigned long waited = millis() - start;
    uint32_t left = (waited < timeoutMs) ? static_cast<uint32_t>(timeoutMs - waited) : 0U;
    int result = ftpWaitReply(transport, reader, left);
    if (result < 100 || result >= 200) {
      return result;
    }

    ftpsProgressPulse();
    if (millis() - start >= timeoutMs) {
      return FTPS_REPLY_TIMEOUT;
    }
  }
}

int ftpReadResponse(IFtpsTransport &transport,
                    char *buf,
                    size_t bufLen,
                    uint32_t timeoutMs = FTPS_REPLY_TIMEOUT_MS) {
  FtpsReplyReader reader;
  ftpReplyReaderInit(reader, buf, bufLen);
  return ftpWaitReply(transport, reader, timeoutMs);
}

int ftpSendCommand(IFtpsTransport &transport,
                   const char *command,
                   char *buf,
                   size_t bufLen) {
  char line[256] = {};
  int lineLen = snprintf(line, sizeof(line), "%s\r\n", command);
  if (lineLen <= 0 || static_cast<size_t>(lineLen) >= sizeof(line)) {
    if (buf != nullptr && bufLen > 0) {
      snprintf(buf, bufLen, "FTP command buffer overflow.");
    }
    return FTPS_REPLY_IO_ERROR;
  }

  if (!writeAll(transport, false, reinterpret_cast<const uint8_t *>(line),
                static_cast<size_t>(lineLen))) {
    if (buf != nullptr && bufLen > 0) {
      snprintf(buf, bufLen, "Failed to write FTP command.");
    }
    return FTPS_REPLY_IO_ERROR;
  }

  return ftpReadResponse(transport, buf, bufLen);
}

// The error code for a transfer that the server ended with a failure reply.
// A server that wants the data connection to reuse the control connection's
// TLS session says so there: vsftpd with 522, others in the text.
FtpsError transferFailureFor(int replyCode, const char *reply, FtpsError fallback) {
  if (replyCode == 522 ||
      containsIgnoreCase(reply, "reuse") ||
      containsIgnoreCase(reply, "not resumed")) {
    return FtpsError::SessionReuseRequired;
  }
  return fallback;
}

// Reads h1,h2,h3,h4,p1,p2 at cursor. Blanks may stand around the commas.
bool parseSixNumbers(const char *cursor, unsigned int parts[6]) {
  for (size_t index = 0; index < 6; ++index) {
    if (!isdigit(static_cast<unsigned char>(*cursor))) {
      return false;
    }

    unsigned int value = 0;
    while (isdigit(static_cast<unsigned char>(*cursor))) {
      value = (value * 10U) + static_cast<unsigned int>(*cursor - '0');
      if (value > 255U) {
        return false;
      }
      ++cursor;
    }
    parts[index] = value;

    while (*cursor == ' ' || *cursor == '\t') {
      ++cursor;
    }

    if (index < 5) {
      if (*cursor != ',') {
        return false;
      }
      ++cursor;
      while (*cursor == ' ' || *cursor == '\t') {
        ++cursor;
      }
    } else if (*cursor == ',') {
      // A seventh number: not an address and a port.
      return false;
    }
  }
  return true;
}

bool parsePasv(const char *response,
               FtpEndpoint &endpoint,
               char *hostBuf,
               size_t hostBufLen) {
  if (response == nullptr) {
    return false;
  }

  // RFC 959 only says that the reply holds h1,h2,h3,h4,p1,p2. Most servers
  // put the six numbers in brackets and some do not, so the first run of six
  // numbers after the reply code is taken.
  const char *cursor = response;
  if (isdigit(static_cast<unsigned char>(cursor[0])) &&
      isdigit(static_cast<unsigned char>(cursor[1])) &&
      isdigit(static_cast<unsigned char>(cursor[2]))) {
    cursor += 3;
  }

  unsigned int parts[6] = {0};
  bool found = false;
  while (*cursor != '\0') {
    if (!isdigit(static_cast<unsigned char>(*cursor))) {
      ++cursor;
      continue;
    }

    if (parseSixNumbers(cursor, parts)) {
      found = true;
      break;
    }

    // Not here: go on behind this whole run of numbers and commas, so that
    // the tail of a longer run is not taken for an address.
    for (;;) {
      while (isdigit(static_cast<unsigned char>(*cursor))) {
        ++cursor;
      }

      const char *next = cursor;
      while (*next == ' ' || *next == '\t') {
        ++next;
      }
      if (*next != ',') {
        break;
      }
      ++next;
      while (*next == ' ' || *next == '\t') {
        ++next;
      }
      if (!isdigit(static_cast<unsigned char>(*next))) {
        break;
      }
      cursor = next;
    }
  }

  if (!found) {
    return false;
  }

  int hostLen = snprintf(hostBuf,
                         hostBufLen,
                         "%u.%u.%u.%u",
                         parts[0],
                         parts[1],
                         parts[2],
                         parts[3]);
  if (hostLen <= 0 || static_cast<size_t>(hostLen) >= hostBufLen) {
    return false;
  }

  endpoint.port = static_cast<uint16_t>((parts[4] << 8U) | parts[5]);
  if (endpoint.port == 0) {
    return false;
  }

  endpoint.host = hostBuf;
  return true;
}

// Takes the path out of a 257 reply: 257 "<path>" ..., where "" stands for a
// quote inside the path. False when there is none or it does not fit.
bool parseQuotedPath(const char *reply, char *out, size_t outSize) {
  if (reply == nullptr || out == nullptr || outSize == 0) {
    return false;
  }

  const char *cursor = strchr(reply, '"');
  if (cursor == nullptr) {
    return false;
  }

  ++cursor;
  size_t length = 0;
  for (;;) {
    if (*cursor == '\0') {
      return false;
    }

    if (*cursor == '"') {
      if (cursor[1] != '"') {
        break;
      }
      ++cursor;
    }

    if (length + 1U >= outSize) {
      return false;
    }
    out[length++] = *cursor;
    ++cursor;
  }

  out[length] = '\0';
  return length > 0;
}

// How the data phase of a download or a listing ended.
enum class DataReadEnd {
  Complete,      // the server ended the data connection
  TooLarge,      // more arrived than the buffer holds
  Stalled,       // nothing arrived for FTPS_DATA_IO_TIMEOUT_MS
  DataError,     // the data connection failed
  ControlLost,   // the control connection failed; finalCode says how
  ServerGaveUp,  // the server ended the transfer with a failure reply
};

// Reads the data connection of a download or a listing to its end.
//
// The control connection is read in the same loop. A server may send the
// reply that ends the transfer (226) while the last data is still on its way
// (pyftpdlib and Pure-FTPd do). The Opta's Ethernet driver has five receive
// buffers for all connections together; a reply left unread keeps one or two
// of them, frames of the data connection are then dropped for lack of a
// buffer, and the download crawls from one resend to the next or stops.
// Taken in as it arrives, the reply is out of the way. finalCode starts as
// FTPS_REPLY_PENDING and holds that reply once it has come.
//
// A buffer that is full is not yet a failure: the stream may end right
// there, so one more byte is asked for to see which it is.
DataReadEnd readDataToEnd(IFtpsTransport &transport,
                          uint8_t *buffer,
                          size_t capacity,
                          size_t &bytesRead,
                          FtpsReplyReader &finalReader,
                          int &finalCode) {
  unsigned long lastProgress = millis();
  for (;;) {
    bool moved = false;

    if (finalCode == FTPS_REPLY_PENDING) {
      int polled = ftpPollReply(transport, finalReader);
      if (polled < 0) {
        finalCode = polled;
        return DataReadEnd::ControlLost;
      }

      // A further 1xx mark is not the end of the transfer. Neither a mark
      // nor the reply that ends it counts as data that moved: the time limit
      // below is for bytes of the data connection, and a reply that started
      // it anew would let a server that sends its reply and no data hold the
      // call for almost twice as long.
      if (polled >= 200) {
        finalCode = polled;
        if (polled != 226 && polled != 250) {
          return DataReadEnd::ServerGaveUp;
        }
      }
    }

    uint8_t spare = 0;
    bool full = (bytesRead >= capacity);
    int readResult = full
        ? transport.dataRead(&spare, 1)
        : transport.dataRead(buffer + bytesRead, capacity - bytesRead);
    if (readResult > 0) {
      if (full) {
        return DataReadEnd::TooLarge;
      }
      bytesRead += static_cast<size_t>(readResult);
      moved = true;
    } else if (readResult == 0) {
      return DataReadEnd::Complete;
    } else if (readResult != NSAPI_ERROR_WOULD_BLOCK) {
      return DataReadEnd::DataError;
    }

    ftpsProgressPulse();
    if (moved) {
      lastProgress = millis();
      continue;
    }

    unsigned long waited = millis() - lastProgress;
    if (waited >= FTPS_DATA_IO_TIMEOUT_MS) {
      return DataReadEnd::Stalled;
    }
    delay(ftpsPollPauseMs(waited));
  }
}

} // namespace

FtpsClient::FtpsClient() = default;

FtpsClient::~FtpsClient() {
  delete _transport;
}

void FtpsClient::setTraceCallback(FtpsTraceCallback callback) {
  _traceCallback = callback;
}

const char *FtpsClient::lastPhase() const {
  return _lastPhase;
}

void FtpsClient::tracePhase(const char *phase) {
  _lastPhase = hasValue(phase) ? phase : "idle";
  if (_traceCallback != nullptr) {
    _traceCallback(_lastPhase);
  }
}

bool FtpsClient::failAndDisconnect(FtpsError code,
                                   char *error,
                                   size_t errorSize,
                                   const char *message) {
  if (_transport != nullptr) {
    _transport->closeAll();
  }
  _connected = false;
  return failWith(_lastError, code, error, errorSize, message);
}

// A command or a transfer got no reply it could go on with: the control
// connection is closed, failed, silent, or the server said 421. The session is
// closed, and the message says which it was and what was waited for.
bool FtpsClient::failLostControl(int replyResult,
                                 const char *reply,
                                 const char *during,
                                 char *error,
                                 size_t errorSize) {
  char message[FTPS_REPLY_BUFFER_SIZE + 64] = {};
  switch (replyResult) {
    case FTPS_REPLY_GOODBYE:
      snprintf(message,
               sizeof(message),
               "The server ended the session (%s): %s",
               during,
               hasValue(reply) ? reply : "421");
      break;
    case FTPS_REPLY_CLOSED:
      snprintf(message,
               sizeof(message),
               "The server closed the control connection (%s).",
               during);
      break;
    case FTPS_REPLY_TIMEOUT:
      snprintf(message,
               sizeof(message),
               "No reply from the server in time (%s).",
               during);
      break;
    default:
      snprintf(message,
               sizeof(message),
               "Control connection lost (%s).",
               during);
      break;
  }

  return failAndDisconnect(FtpsError::ConnectionFailed, error, errorSize, message);
}

// Ends a transfer that failed after the server had accepted its command. The
// data connection is closed already.
//
// The server still owes the reply that ends the transfer (226, 425, 426, 451,
// 522 ...) unless knownReply already holds it. That reply has to be read here:
// left unread, the next command would take it for its own answer, and every
// command after it would be one reply behind. When it does not come within
// FTPS_ABANDONED_REPLY_TIMEOUT_MS it could still come later, so the session is
// closed and the caller is told so with ConnectionFailed.
bool FtpsClient::failTransfer(FtpsError code,
                              const char *message,
                              FtpsReplyReader &reader,
                              int knownReply,
                              char *error,
                              size_t errorSize) {
  char text[FTPS_REPLY_BUFFER_SIZE + 160] = {};
  int replyCode = knownReply;
  if (replyCode == FTPS_REPLY_PENDING) {
    replyCode = ftpWaitFinalReply(*_transport, reader, FTPS_ABANDONED_REPLY_TIMEOUT_MS);
  }

  if (replyCode == FTPS_REPLY_GOODBYE) {
    snprintf(text, sizeof(text), "%s The server ended the session: %s", message, reader.buf);
    return failAndDisconnect(FtpsError::ConnectionFailed, error, errorSize, text);
  }

  if (replyCode < 0) {
    snprintf(text,
             sizeof(text),
             "%s %s",
             message,
             (replyCode == FTPS_REPLY_TIMEOUT)
                 ? "No reply ended the transfer in time, so the session was closed."
                 : "The control connection was lost as well.");
    return failAndDisconnect(FtpsError::ConnectionFailed, error, errorSize, text);
  }

  if (replyCode == 226 || replyCode == 250) {
    // The server had finished its side before it saw the transfer given up.
    snprintf(text, sizeof(text), "%s", message);
  } else {
    code = transferFailureFor(replyCode, reader.buf, code);
    snprintf(text, sizeof(text), "%s Server reply: %s", message, reader.buf);
  }
  return failWith(_lastError, code, error, errorSize, text);
}

// The TLS handshake on a data connection failed. `error` holds the
// transport's text.
bool FtpsClient::failDataTls(FtpsReplyReader &reader, char *error, size_t errorSize) {
  char message[160] = {};
  snprintf(message,
           sizeof(message),
           "%s",
           hasValue(error) ? error : "Data-channel TLS handshake failed.");

  if (_transport->getLastTlsFailure() == FtpTlsFailure::Trust) {
    // The data connection showed a certificate that the pin or the root CA
    // does not accept. This session is not used any further.
    return failAndDisconnect(FtpsError::CertValidationFailed, error, errorSize, message);
  }

  return failTransfer(FtpsError::DataTlsHandshakeFailed,
                      message,
                      reader,
                      FTPS_REPLY_PENDING,
                      error,
                      errorSize);
}

// Asks the server whether remoteDir is a folder that is there, by changing
// into it and back. Returns 1 when it is, 0 when it is not or cannot be told,
// and -1 when the session was closed over it (error and lastError() are set).
int FtpsClient::probeDirectory(const char *remoteDir, char *error, size_t errorSize) {
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommand(*_transport, "PWD", reply, sizeof(reply));
  if (code < 0) {
    failLostControl(code, reply, "PWD", error, errorSize);
    return -1;
  }

  // Without a way back the working directory is left alone.
  char reason[96] = {};
  char startDir[FTPS_COMMAND_BUFFER_SIZE] = {};
  if (code != 257 ||
      !parseQuotedPath(reply, startDir, sizeof(startDir)) ||
      !checkPathArg("CWD", startDir, "The working directory", reason, sizeof(reason))) {
    return 0;
  }

  code = ftpSendCommandWithArg(*_transport, "CWD", remoteDir, reply, sizeof(reply), nullptr, 0);
  if (code < 0) {
    failLostControl(code, reply, "CWD", error, errorSize);
    return -1;
  }

  if (code < 200 || code >= 300) {
    return 0;
  }

  code = ftpSendCommandWithArg(*_transport, "CWD", startDir, reply, sizeof(reply), nullptr, 0);
  if (code < 0) {
    failLostControl(code, reply, "CWD", error, errorSize);
    return -1;
  }

  if (code < 200 || code >= 300) {
    // Relative paths would now mean another place than the caller thinks.
    failAndDisconnect(FtpsError::ConnectionFailed,
                      error,
                      errorSize,
                      "Could not return to the working directory after checking a folder; the session was closed.");
    return -1;
  }

  return 1;
}

bool FtpsClient::begin(NetworkInterface *network, char *error, size_t errorSize) {
  clearError(error, errorSize);

  if (network == nullptr) {
    return failWith(
        _lastError,
        FtpsError::NetworkNotInitialized,
        error,
        errorSize,
        "NetworkInterface is null. Call Ethernet.begin() and pass Ethernet.getNetwork() to FtpsClient.begin().");
  }

  delete _transport;
  _transport = new (std::nothrow) MbedSecureSocketFtpsTransport(network);
  if (_transport == nullptr) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Failed to allocate MbedSecureSocketFtpsTransport.");
  }

  _activeConfig = FtpsServerConfig();
  memset(_activeHost, 0, sizeof(_activeHost));
  memset(_activeUser, 0, sizeof(_activeUser));
  memset(_activePassword, 0, sizeof(_activePassword));
  memset(_activeTlsServerName, 0, sizeof(_activeTlsServerName));
  memset(_activeRootCaPem, 0, sizeof(_activeRootCaPem));
  memset(_normalizedFingerprint, 0, sizeof(_normalizedFingerprint));
  _connected = false;
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::mkd(const char *remoteDir, char *error, size_t errorSize) {
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before mkd().");
  }

  if (!hasValue(remoteDir)) {
    return failWith(
        _lastError,
        FtpsError::DirectoryCreateFailed,
        error,
        errorSize,
        "remoteDir is required for mkd().");
  }

  char reason[96] = {};
  if (!checkPathArg("MKD", remoteDir, "remoteDir", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::DirectoryCreateFailed, error, errorSize, reason);
  }

  tracePhase("mkd:send");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommandWithArg(*_transport,
                                   "MKD",
                                   remoteDir,
                                   reply,
                                   sizeof(reply),
                                   error,
                                   errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "MKD", error, errorSize);
  }

  if (code == 257 || code == 250 || code == 521 ||
      (code == 550 && ftpReplyLooksLikeExistingPath(reply))) {
    tracePhase("mkd:done");
    _lastError = FtpsError::None;
    return true;
  }

  if (code == 550) {
    // 550 also stands for "it is there already", and not every server says so
    // in words (vsftpd: "550 Create directory operation failed."). The folder
    // is there when the server lets us change into it.
    tracePhase("mkd:check-exists");
    int present = probeDirectory(remoteDir, error, errorSize);
    if (present < 0) {
      return false;
    }

    if (present > 0) {
      tracePhase("mkd:done");
      _lastError = FtpsError::None;
      return true;
    }
  }

  return failWith(
      _lastError,
      FtpsError::DirectoryCreateFailed,
      error,
      errorSize,
      hasValue(reply) ? reply : "MKD was rejected.");
}

bool FtpsClient::size(const char *remotePath,
                      size_t &remoteBytes,
                      char *error,
                      size_t errorSize) {
  remoteBytes = 0;
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before size().");
  }

  if (!hasValue(remotePath)) {
    return failWith(
        _lastError,
        FtpsError::SizeQueryFailed,
        error,
        errorSize,
        "remotePath is required for size().");
  }

  char reason[96] = {};
  if (!checkPathArg("SIZE", remotePath, "remotePath", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::SizeQueryFailed, error, errorSize, reason);
  }

  tracePhase("size:send");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommandWithArg(*_transport,
                                   "SIZE",
                                   remotePath,
                                   reply,
                                   sizeof(reply),
                                   error,
                                   errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "SIZE", error, errorSize);
  }

  if (code != 213) {
    return failWith(
        _lastError,
        FtpsError::SizeQueryFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "SIZE was rejected.");
  }

  if (!parseSizeReplyBytes(reply, remoteBytes)) {
    return failWith(
        _lastError,
        FtpsError::SizeQueryFailed,
        error,
        errorSize,
        "Server returned a malformed SIZE reply.");
  }

  tracePhase("size:done");
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::list(const char *remotePath,
                      char *listingText,
                      size_t listingTextSize,
                      size_t &bytesRead,
                      char *error,
                      size_t errorSize) {
  bytesRead = 0;
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before list().");
  }

  if (listingText == nullptr || listingTextSize == 0) {
    return failWith(
        _lastError,
        FtpsError::ListFailed,
        error,
        errorSize,
        "A non-empty destination buffer is required for list().");
  }

  listingText[0] = '\0';
  const char *targetPath = hasValue(remotePath) ? remotePath : ".";

  char reason[96] = {};
  if (!checkPathArg("MLSD", targetPath, "remotePath", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::ListFailed, error, errorSize, reason);
  }

  tracePhase("list:pasv");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommand(*_transport, "PASV", reply, sizeof(reply));
  if (code < 0) {
    return failLostControl(code, reply, "PASV", error, errorSize);
  }

  if (code != 227) {
    return failWith(
        _lastError,
        FtpsError::PassiveModeRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "PASV was rejected.");
  }

  char dataHost[32] = {};
  FtpEndpoint dataEndpoint = {};
  if (!parsePasv(reply, dataEndpoint, dataHost, sizeof(dataHost))) {
    return failWith(
        _lastError,
        FtpsError::PasvParseFailed,
        error,
        errorSize,
        "Failed to parse PASV response.");
  }

  // Do not trust server-provided PASV host redirection by default.
  dataEndpoint.host = _activeConfig.host;

  FtpTlsConfig tls = {};
  tls.securityMode = FtpTlsSecurityMode::ExplicitTls;
  tls.serverName = _activeConfig.tlsServerName;
  tls.pinnedFingerprint =
      (_activeConfig.trustMode == FtpsTrustMode::Fingerprint) ? _normalizedFingerprint : nullptr;
  tls.rootCaPem = (_activeConfig.trustMode == FtpsTrustMode::ImportedCert) ? _activeConfig.rootCaPem : nullptr;
  tls.validateServerCert = _activeConfig.validateServerCert;

  tracePhase("list:data-open");
  if (!_transport->openDataChannel(dataEndpoint, error, errorSize)) {
    return failWith(
        _lastError,
        FtpsError::DataConnectionFailed,
        error,
        errorSize,
        hasValue(error) ? error : "Failed to open passive data channel for list().");
  }

  tracePhase("list:mlsd");
  code = ftpSendCommandWithArg(*_transport,
                               "MLSD",
                               targetPath,
                               reply,
                               sizeof(reply),
                               error,
                               errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "MLSD", error, errorSize);
  }

  if (code != 125 && code != 150) {
    tracePhase("list:list");
    code = ftpSendCommandWithArg(*_transport,
                                 "LIST",
                                 targetPath,
                                 reply,
                                 sizeof(reply),
                                 error,
                                 errorSize);
    if (code < 0) {
      return failLostControl(code, reply, "LIST", error, errorSize);
    }
    if (code != 125 && code != 150) {
      _transport->closeData();
      return failWith(
          _lastError,
          FtpsError::ListFailed,
          error,
          errorSize,
          hasValue(reply) ? reply : "MLSD/LIST was rejected.");
    }
  }

  // From here on the server owes the reply that ends the transfer.
  FtpsReplyReader finalReader;
  ftpReplyReaderInit(finalReader, reply, sizeof(reply));
  int finalCode = FTPS_REPLY_PENDING;

  tracePhase("list:data-tls");
  if (!_transport->upgradeDataToTls(tls, error, errorSize)) {
    return failDataTls(finalReader, error, errorSize);
  }

  tracePhase("list:read");
  DataReadEnd dataEnd = readDataToEnd(*_transport,
                                      reinterpret_cast<uint8_t *>(listingText),
                                      listingTextSize - 1U,
                                      bytesRead,
                                      finalReader,
                                      finalCode);
  tracePhase("list:data-close");
  _transport->closeData();

  if (dataEnd != DataReadEnd::Complete) {
    listingText[0] = '\0';
    bytesRead = 0;
    switch (dataEnd) {
      case DataReadEnd::ControlLost:
        return failLostControl(finalCode, reply, "LIST/MLSD transfer", error, errorSize);
      case DataReadEnd::ServerGaveUp:
        return failWith(
            _lastError,
            transferFailureFor(finalCode, reply, FtpsError::FinalReplyFailed),
            error,
            errorSize,
            hasValue(reply) ? reply : "Final list reply was not successful.");
      case DataReadEnd::TooLarge:
        return failTransfer(FtpsError::ListFailed,
                            "List output exceeded destination buffer.",
                            finalReader, finalCode, error, errorSize);
      case DataReadEnd::Stalled:
        return failTransfer(FtpsError::ListFailed,
                            "Timed out while reading list data channel.",
                            finalReader, finalCode, error, errorSize);
      default:
        return failTransfer(FtpsError::ListFailed,
                            "Failed while reading list data channel.",
                            finalReader, finalCode, error, errorSize);
    }
  }

  listingText[bytesRead] = '\0';

  tracePhase("list:final-reply");
  if (finalCode == FTPS_REPLY_PENDING) {
    finalCode = ftpWaitFinalReply(*_transport, finalReader, FTPS_REPLY_TIMEOUT_MS);
  }

  if (finalCode < 0) {
    listingText[0] = '\0';
    bytesRead = 0;
    return failLostControl(finalCode, reply, "final LIST/MLSD reply", error, errorSize);
  }

  if (finalCode != 226 && finalCode != 250) {
    listingText[0] = '\0';
    bytesRead = 0;
    return failWith(
        _lastError,
        transferFailureFor(finalCode, reply, FtpsError::FinalReplyFailed),
        error,
        errorSize,
        hasValue(reply) ? reply : "Final list reply was not successful.");
  }

  tracePhase("list:done");
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::dele(const char *remotePath, char *error, size_t errorSize) {
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before dele().");
  }

  if (!hasValue(remotePath)) {
    return failWith(
        _lastError,
        FtpsError::DeleteFailed,
        error,
        errorSize,
        "remotePath is required for dele().");
  }

  char reason[96] = {};
  if (!checkPathArg("DELE", remotePath, "remotePath", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::DeleteFailed, error, errorSize, reason);
  }

  tracePhase("dele:send");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommandWithArg(*_transport,
                                   "DELE",
                                   remotePath,
                                   reply,
                                   sizeof(reply),
                                   error,
                                   errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "DELE", error, errorSize);
  }

  if (code != 250) {
    return failWith(
        _lastError,
        FtpsError::DeleteFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "DELE was rejected.");
  }

  tracePhase("dele:done");
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::rmd(const char *remoteDir, char *error, size_t errorSize) {
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before rmd().");
  }

  if (!hasValue(remoteDir)) {
    return failWith(
        _lastError,
        FtpsError::DirectoryRemoveFailed,
        error,
        errorSize,
        "remoteDir is required for rmd().");
  }

  char reason[96] = {};
  if (!checkPathArg("RMD", remoteDir, "remoteDir", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::DirectoryRemoveFailed, error, errorSize, reason);
  }

  tracePhase("rmd:send");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommandWithArg(*_transport,
                                   "RMD",
                                   remoteDir,
                                   reply,
                                   sizeof(reply),
                                   error,
                                   errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "RMD", error, errorSize);
  }

  if (code != 250) {
    return failWith(
        _lastError,
        FtpsError::DirectoryRemoveFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "RMD was rejected.");
  }

  tracePhase("rmd:done");
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::rename(const char *fromPath,
                        const char *toPath,
                        char *error,
                        size_t errorSize) {
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before rename().");
  }

  if (!hasValue(fromPath) || !hasValue(toPath)) {
    return failWith(
        _lastError,
        FtpsError::RenameFailed,
        error,
        errorSize,
        "fromPath and toPath are required for rename().");
  }

  // Both paths are checked before the first command goes out, so that a bad
  // toPath does not leave an RNFR without its RNTO.
  char reason[96] = {};
  if (!checkPathArg("RNFR", fromPath, "fromPath", reason, sizeof(reason)) ||
      !checkPathArg("RNTO", toPath, "toPath", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::RenameFailed, error, errorSize, reason);
  }

  tracePhase("rename:rnfr");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommandWithArg(*_transport,
                                   "RNFR",
                                   fromPath,
                                   reply,
                                   sizeof(reply),
                                   error,
                                   errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "RNFR", error, errorSize);
  }

  if (code != 350) {
    return failWith(
        _lastError,
        FtpsError::RenameFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "RNFR was rejected.");
  }

  tracePhase("rename:rnto");
  code = ftpSendCommandWithArg(*_transport,
                               "RNTO",
                               toPath,
                               reply,
                               sizeof(reply),
                               error,
                               errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "RNTO", error, errorSize);
  }

  if (code != 250) {
    return failWith(
        _lastError,
        FtpsError::RenameFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "RNTO was rejected.");
  }

  tracePhase("rename:done");
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::connect(const FtpsServerConfig &config, char *error, size_t errorSize) {
  clearError(error, errorSize);

  if (_transport == nullptr) {
    return failWith(
        _lastError,
        FtpsError::NetworkNotInitialized,
        error,
        errorSize,
        "Call FtpsClient.begin() before connect().");
  }

  // Everything about the configuration is checked before the session that
  // may be open is closed and before any stored value is changed. A call that
  // is refused here leaves the client exactly as it was.
  if (!hasValue(config.host)) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "FtpsServerConfig.host is required.");
  }

  if (!hasValue(config.user)) {
    return failWith(
        _lastError,
        FtpsError::LoginRejected,
        error,
        errorSize,
        "FtpsServerConfig.user is required.");
  }

  if (!hasValue(config.password)) {
    return failWith(
        _lastError,
        FtpsError::LoginRejected,
        error,
        errorSize,
        "FtpsServerConfig.password is required.");
  }

  if (config.port == 0) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "FtpsServerConfig.port must be non-zero.");
  }

  // Current library policy is fail-closed certificate validation.
  if (!config.validateServerCert) {
    return failWith(
        _lastError,
        FtpsError::CertValidationFailed,
        error,
        errorSize,
        "validateServerCert=false is not supported in this build.");
  }

  if (config.trustMode != FtpsTrustMode::Fingerprint &&
      config.trustMode != FtpsTrustMode::ImportedCert) {
    return failWith(
        _lastError,
        FtpsError::CertValidationFailed,
        error,
        errorSize,
        "Unsupported FtpsTrustMode value.");
  }

  if (strlen(config.host) >= sizeof(_activeHost)) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "FtpsServerConfig.host is too long.");
  }

  if (strlen(config.user) >= sizeof(_activeUser)) {
    return failWith(
        _lastError,
        FtpsError::LoginRejected,
        error,
        errorSize,
        "FtpsServerConfig.user is too long.");
  }

  if (strlen(config.password) >= sizeof(_activePassword)) {
    return failWith(
        _lastError,
        FtpsError::LoginRejected,
        error,
        errorSize,
        "FtpsServerConfig.password is too long.");
  }

  if (!hasNoControlChars(config.user) || !hasNoControlChars(config.password)) {
    return failWith(
        _lastError,
        FtpsError::LoginRejected,
        error,
        errorSize,
        "FtpsServerConfig.user or password contains a control character.");
  }

  // Sized like _activeHost, so a name taken from the host fits as well.
  if (hasValue(config.tlsServerName) &&
      strlen(config.tlsServerName) >= sizeof(_activeTlsServerName)) {
    return failWith(
        _lastError,
        FtpsError::CertValidationFailed,
        error,
        errorSize,
        "FtpsServerConfig.tlsServerName is too long.");
  }

  char normalizedFingerprint[sizeof(_normalizedFingerprint)] = {};
  if (config.trustMode == FtpsTrustMode::Fingerprint) {
    if (!hasValue(config.fingerprint) ||
        !ftpsTrustNormalizeFingerprint(config.fingerprint,
                                       normalizedFingerprint,
                                       sizeof(normalizedFingerprint))) {
      return failWith(
          _lastError,
          FtpsError::CertValidationFailed,
          error,
          errorSize,
          "Fingerprint trust is selected, but the SHA-256 fingerprint is missing or malformed.");
    }
  }

  if (config.trustMode == FtpsTrustMode::ImportedCert) {
    if (!hasValue(config.rootCaPem) ||
        !ftpsTrustValidatePem(config.rootCaPem, FTPS_MAX_PEM_SIZE) ||
        strlen(config.rootCaPem) >= sizeof(_activeRootCaPem)) {
      return failWith(
          _lastError,
          FtpsError::CertValidationFailed,
          error,
          errorSize,
          "ImportedCert trust is selected, but the root CA PEM is missing, malformed or too large.");
    }

    if (isIpLiteral(config.host) && !hasValue(config.tlsServerName)) {
      return failWith(
          _lastError,
          FtpsError::CertValidationFailed,
          error,
          errorSize,
          "ImportedCert trust with an IP host requires tlsServerName for hostname verification.");
    }
  }

  // The configuration is good: the session that may be open ends here.
  _transport->closeAll();
  _connected = false;

  // Reset per-session counters. The reconnect-between-stores opt-in is
  // intentionally left unchanged so the application does not have to
  // re-enable it after every reconnect cycle.
  _storesSinceConnect = 0;

  // reconnect() hands the stored root CA back in. It is too large for a copy
  // on the stack, so it is left where it is.
  bool keepStoredPem = (config.trustMode == FtpsTrustMode::ImportedCert &&
                        config.rootCaPem == _activeRootCaPem);

  _activeConfig = FtpsServerConfig();
  memset(_activeHost, 0, sizeof(_activeHost));
  memset(_activeUser, 0, sizeof(_activeUser));
  memset(_activePassword, 0, sizeof(_activePassword));
  memset(_activeTlsServerName, 0, sizeof(_activeTlsServerName));
  if (!keepStoredPem) {
    memset(_activeRootCaPem, 0, sizeof(_activeRootCaPem));
  }

  // The lengths were checked above, so every copy below fits.
  snprintf(_activeHost, sizeof(_activeHost), "%s", config.host);
  snprintf(_activeUser, sizeof(_activeUser), "%s", config.user);
  snprintf(_activePassword, sizeof(_activePassword), "%s", config.password);
  memcpy(_normalizedFingerprint, normalizedFingerprint, sizeof(_normalizedFingerprint));

  _activeConfig.host = _activeHost;
  _activeConfig.port = config.port;
  _activeConfig.user = _activeUser;
  _activeConfig.password = _activePassword;
  _activeConfig.trustMode = config.trustMode;
  _activeConfig.validateServerCert = config.validateServerCert;

  // Without a tlsServerName the host stands in for it, unless the host is an
  // IP address: an address is not a name a certificate is checked against,
  // and it is not sent as SNI.
  if (hasValue(config.tlsServerName)) {
    snprintf(_activeTlsServerName, sizeof(_activeTlsServerName), "%s", config.tlsServerName);
    _activeConfig.tlsServerName = _activeTlsServerName;
  } else if (!isIpLiteral(_activeConfig.host)) {
    snprintf(_activeTlsServerName, sizeof(_activeTlsServerName), "%s", _activeConfig.host);
    _activeConfig.tlsServerName = _activeTlsServerName;
  }

  if (_activeConfig.trustMode == FtpsTrustMode::Fingerprint) {
    _activeConfig.fingerprint = _normalizedFingerprint;
    _activeConfig.rootCaPem = nullptr;
  } else {
    if (!keepStoredPem) {
      snprintf(_activeRootCaPem, sizeof(_activeRootCaPem), "%s", config.rootCaPem);
    }
    _activeConfig.rootCaPem = _activeRootCaPem;
    _activeConfig.fingerprint = nullptr;
  }

  FtpEndpoint endpoint = {_activeConfig.host, _activeConfig.port};
  FtpTlsConfig tls = {};
  tls.securityMode = FtpTlsSecurityMode::ExplicitTls;
  tls.serverName = _activeConfig.tlsServerName;
  tls.pinnedFingerprint =
      (_activeConfig.trustMode == FtpsTrustMode::Fingerprint) ? _normalizedFingerprint : nullptr;
  tls.rootCaPem = (_activeConfig.trustMode == FtpsTrustMode::ImportedCert) ? _activeConfig.rootCaPem : nullptr;
  tls.validateServerCert = _activeConfig.validateServerCert;

  tracePhase("connect:tcp-open");
  if (!_transport->connectControl(endpoint, tls, error, errorSize)) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        hasValue(error) ? error : "TCP control connection failed.");
  }

  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  tracePhase("connect:banner");
  int code = ftpReadResponse(*_transport, reply, sizeof(reply));
  if (code != 220) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::BannerReadFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "Failed to read FTP banner.");
  }

  tracePhase("connect:auth-tls");
  code = ftpSendCommand(*_transport, "AUTH TLS", reply, sizeof(reply));
  if (code != 234 && code > 0) {
    code = ftpSendCommand(*_transport, "AUTH SSL", reply, sizeof(reply));
  }
  if (code != 234) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::AuthTlsRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "AUTH TLS was rejected by the server.");
  }

  tracePhase("connect:control-tls");
  if (!_transport->upgradeControlToTls(tls, error, errorSize)) {
    // A certificate that fails the pin or the CA check is a trust failure.
    // Anything else that stops the handshake (no common TLS version or
    // cipher, a timeout, a connection that broke) is a handshake failure.
    FtpsError failure = (_transport->getLastTlsFailure() == FtpTlsFailure::Trust)
        ? FtpsError::CertValidationFailed
        : FtpsError::ControlTlsHandshakeFailed;

    _transport->closeAll();
    return failWith(
        _lastError,
        failure,
        error,
        errorSize,
        hasValue(error) ? error : "Control-channel TLS handshake failed.");
  }

  tracePhase("connect:pbsz");
  code = ftpSendCommand(*_transport, "PBSZ 0", reply, sizeof(reply));
  if (code != 200) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::PbszRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "PBSZ 0 was rejected.");
  }

  tracePhase("connect:prot-p");
  code = ftpSendCommand(*_transport, "PROT P", reply, sizeof(reply));
  if (code != 200) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::ProtPRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "PROT P was rejected.");
  }

  tracePhase("connect:user");
  code = ftpSendCommandWithArg(*_transport,
                               "USER",
                               _activeConfig.user,
                               reply,
                               sizeof(reply),
                               error,
                               errorSize);
  if (code == 331) {
    tracePhase("connect:pass");
    code = ftpSendCommandWithArg(*_transport,
                                 "PASS",
                                 _activeConfig.password,
                                 reply,
                                 sizeof(reply),
                                 error,
                                 errorSize);
    if (code != 230 && code != 232) {
      _transport->closeAll();
      return failWith(
          _lastError,
          FtpsError::LoginRejected,
          error,
          errorSize,
          hasValue(reply) ? reply : "PASS failed.");
    }
  } else if (code != 230 && code != 232) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::LoginRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "USER failed.");
  }

  tracePhase("connect:type-i");
  code = ftpSendCommand(*_transport, "TYPE I", reply, sizeof(reply));
  if (code != 200) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::TypeRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "TYPE I was rejected.");
  }

  tracePhase("connect:done");
  _connected = true;
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::store(const char *remotePath, const uint8_t *data, size_t length,
                       char *error, size_t errorSize) {
  tracePhase("store:entry");
  clearError(error, errorSize);

  tracePhase("store:check-transport");
  if (_transport == nullptr || !_connected) {
    tracePhase("store:not-connected");
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before store().");
  }

  // The arguments are checked before anything is sent, so that a call that
  // cannot work leaves the session as it is.
  tracePhase("store:check-remotepath");
  if (!hasValue(remotePath)) {
    return failWith(
        _lastError,
        FtpsError::TransferFailed,
        error,
        errorSize,
        "remotePath is required for store().");
  }

  char reason[96] = {};
  if (!checkPathArg("STOR", remotePath, "remotePath", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::TransferFailed, error, errorSize, reason);
  }

  tracePhase("store:check-data");
  if (length > 0 && data == nullptr) {
    return failWith(
        _lastError,
        FtpsError::TransferFailed,
        error,
        errorSize,
        "data is null but store() length is non-zero.");
  }

  // Opt-in workaround for Mbed-OS socket teardown issues that can leave
  // the control channel in a zombie state after a successful upload.
  // When enabled, perform a full QUIT-less close + reconnect before any
  // store() after the first one.
  if (_reconnectBetweenStores && _storesSinceConnect > 0) {
    tracePhase("store:auto-reconnect");
    if (!reconnect(error, errorSize)) {
      tracePhase("store:auto-reconnect-failed");
      return false;
    }
    tracePhase("store:auto-reconnect-ok");
  }

  tracePhase("store:alloc-reply");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  tracePhase("store:pasv");
  int code = ftpSendCommand(*_transport, "PASV", reply, sizeof(reply));
  if (code < 0) {
    return failLostControl(code, reply, "PASV", error, errorSize);
  }

  if (code != 227) {
    return failWith(
        _lastError,
        FtpsError::PassiveModeRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "PASV was rejected.");
  }

  char dataHost[32] = {};
  FtpEndpoint dataEndpoint = {};
  if (!parsePasv(reply, dataEndpoint, dataHost, sizeof(dataHost))) {
    return failWith(
        _lastError,
        FtpsError::PasvParseFailed,
        error,
        errorSize,
        "Failed to parse PASV response.");
  }

  // Do not trust server-provided PASV host redirection by default.
  dataEndpoint.host = _activeConfig.host;

  FtpTlsConfig tls = {};
  tls.securityMode = FtpTlsSecurityMode::ExplicitTls;
  tls.serverName = _activeConfig.tlsServerName;
  tls.pinnedFingerprint =
      (_activeConfig.trustMode == FtpsTrustMode::Fingerprint) ? _normalizedFingerprint : nullptr;
  tls.rootCaPem = (_activeConfig.trustMode == FtpsTrustMode::ImportedCert) ? _activeConfig.rootCaPem : nullptr;
  tls.validateServerCert = _activeConfig.validateServerCert;

  tracePhase("store:data-open");
  // RFC 4217 §9: open the TCP data connection first, send the transfer command
  // over the control channel, then perform the TLS handshake on the data side.
  // Reversing this order (TLS before STOR) causes servers such as pyftpdlib
  // to hang because they only wrap the data socket with TLS after they have
  // accepted the STOR command.
  if (!_transport->openDataChannel(dataEndpoint, error, errorSize)) {
    return failWith(
        _lastError,
        FtpsError::DataConnectionFailed,
        error,
        errorSize,
        hasValue(error) ? error : "Failed to open the passive data TCP connection.");
  }

  tracePhase("store:stor");
  code = ftpSendCommandWithArg(*_transport,
                               "STOR",
                               remotePath,
                               reply,
                               sizeof(reply),
                               error,
                               errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "STOR", error, errorSize);
  }

  if (code != 125 && code != 150) {
    _transport->closeData();
    return failWith(
        _lastError,
        FtpsError::TransferFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "STOR was rejected.");
  }

  // From here on the server owes the reply that ends the transfer.
  FtpsReplyReader finalReader;
  ftpReplyReaderInit(finalReader, reply, sizeof(reply));

  // Now upgrade the data connection to TLS (server is ready after sending 125/150).
  tracePhase("store:data-tls");
  if (!_transport->upgradeDataToTls(tls, error, errorSize)) {
    return failDataTls(finalReader, error, errorSize);
  }

  tracePhase("store:write");
  if (length > 0 && !writeAll(*_transport, true, data, length)) {
    _transport->closeData();
    return failTransfer(FtpsError::TransferFailed,
                        "Failed while writing the protected FTPS data channel.",
                        finalReader,
                        FTPS_REPLY_PENDING,
                        error,
                        errorSize);
  }

  // The end of the data connection is the end of the file for the server, and
  // the TLS closing message is what tells it that nothing was cut off. It is
  // given a moment to get into the send buffer behind the file's last bytes.
  tracePhase("store:data-close");
  _transport->closeDataAfterWrite(FTPS_CLOSE_NOTIFY_WAIT_MS);

  if (FTPS_SKIP_STORE_FINAL_REPLY_DIAG) {
    tracePhase("store:final-reply-skipped");
    _lastError = FtpsError::None;
    return true;
  }

  // The server writes the file out before it answers, so this reply gets the
  // same time as any other. An upload is only done when it has said so.
  tracePhase("store:final-reply-read");
  code = ftpWaitFinalReply(*_transport, finalReader, FTPS_REPLY_TIMEOUT_MS);
  tracePhase("store:final-reply-got");

  if (code < 0) {
    tracePhase("store:final-reply-failed");
    return failLostControl(code, reply, "final STOR reply", error, errorSize);
  }

  if (code != 226 && code != 250) {
    tracePhase("store:final-reply-bad-code");
    return failWith(
        _lastError,
        transferFailureFor(code, reply, FtpsError::FinalReplyFailed),
        error,
        errorSize,
        hasValue(reply) ? reply : "Final STOR reply was not successful.");
  }

  tracePhase("store:done");
  _lastError = FtpsError::None;
  ++_storesSinceConnect;
  return true;
}

bool FtpsClient::retrieve(const char *remotePath, uint8_t *buffer, size_t bufferSize,
                          size_t &bytesRead, char *error, size_t errorSize) {
  bytesRead = 0;
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "Call connect() before retrieve().");
  }

  if (!hasValue(remotePath)) {
    return failWith(
        _lastError,
        FtpsError::TransferFailed,
        error,
        errorSize,
        "remotePath is required for retrieve().");
  }

  char reason[96] = {};
  if (!checkPathArg("RETR", remotePath, "remotePath", reason, sizeof(reason))) {
    return failWith(_lastError, FtpsError::TransferFailed, error, errorSize, reason);
  }

  if (buffer == nullptr || bufferSize == 0) {
    return failWith(
        _lastError,
        FtpsError::TransferFailed,
        error,
        errorSize,
        "A non-empty destination buffer is required for retrieve().");
  }

  tracePhase("retrieve:pasv");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommand(*_transport, "PASV", reply, sizeof(reply));
  if (code < 0) {
    return failLostControl(code, reply, "PASV", error, errorSize);
  }

  if (code != 227) {
    return failWith(
        _lastError,
        FtpsError::PassiveModeRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "PASV was rejected.");
  }

  char dataHost[32] = {};
  FtpEndpoint dataEndpoint = {};
  if (!parsePasv(reply, dataEndpoint, dataHost, sizeof(dataHost))) {
    return failWith(
        _lastError,
        FtpsError::PasvParseFailed,
        error,
        errorSize,
        "Failed to parse PASV response.");
  }

  // Do not trust server-provided PASV host redirection by default.
  dataEndpoint.host = _activeConfig.host;

  FtpTlsConfig tls = {};
  tls.securityMode = FtpTlsSecurityMode::ExplicitTls;
  tls.serverName = _activeConfig.tlsServerName;
  tls.pinnedFingerprint =
      (_activeConfig.trustMode == FtpsTrustMode::Fingerprint) ? _normalizedFingerprint : nullptr;
  tls.rootCaPem = (_activeConfig.trustMode == FtpsTrustMode::ImportedCert) ? _activeConfig.rootCaPem : nullptr;
  tls.validateServerCert = _activeConfig.validateServerCert;

  tracePhase("retrieve:data-open");
  // RFC 4217 §9: TCP connect first, then send RETR, then upgrade to TLS.
  if (!_transport->openDataChannel(dataEndpoint, error, errorSize)) {
    return failWith(
        _lastError,
        FtpsError::DataConnectionFailed,
        error,
        errorSize,
        hasValue(error) ? error : "Failed to open the passive data TCP connection.");
  }

  tracePhase("retrieve:retr");
  code = ftpSendCommandWithArg(*_transport,
                               "RETR",
                               remotePath,
                               reply,
                               sizeof(reply),
                               error,
                               errorSize);
  if (code < 0) {
    return failLostControl(code, reply, "RETR", error, errorSize);
  }

  if (code != 125 && code != 150) {
    _transport->closeData();
    return failWith(
        _lastError,
        FtpsError::TransferFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "RETR was rejected.");
  }

  // From here on the server owes the reply that ends the transfer.
  FtpsReplyReader finalReader;
  ftpReplyReaderInit(finalReader, reply, sizeof(reply));
  int finalCode = FTPS_REPLY_PENDING;

  tracePhase("retrieve:data-tls");
  if (!_transport->upgradeDataToTls(tls, error, errorSize)) {
    return failDataTls(finalReader, error, errorSize);
  }

  tracePhase("retrieve:read");
  DataReadEnd dataEnd = readDataToEnd(*_transport,
                                      buffer,
                                      bufferSize,
                                      bytesRead,
                                      finalReader,
                                      finalCode);
  // Asked before the data connection is closed: did the server end the
  // stream with the TLS closing message, or did the connection just end?
  bool endedCleanly = (dataEnd == DataReadEnd::Complete) && _transport->dataEndedCleanly();

  tracePhase("retrieve:data-close");
  _transport->closeData();

  if (dataEnd != DataReadEnd::Complete) {
    bytesRead = 0;
    switch (dataEnd) {
      case DataReadEnd::ControlLost:
        return failLostControl(finalCode, reply, "RETR transfer", error, errorSize);
      case DataReadEnd::ServerGaveUp:
        return failWith(
            _lastError,
            transferFailureFor(finalCode, reply, FtpsError::FinalReplyFailed),
            error,
            errorSize,
            hasValue(reply) ? reply : "Final RETR reply was not successful.");
      case DataReadEnd::TooLarge:
        return failTransfer(FtpsError::TransferFailed,
                            "The destination buffer was too small for the downloaded file.",
                            finalReader, finalCode, error, errorSize);
      case DataReadEnd::Stalled:
        return failTransfer(FtpsError::TransferFailed,
                            "Timed out while reading the protected FTPS data channel.",
                            finalReader, finalCode, error, errorSize);
      default:
        return failTransfer(FtpsError::TransferFailed,
                            "Failed while reading the protected FTPS data channel.",
                            finalReader, finalCode, error, errorSize);
    }
  }

  tracePhase("retrieve:final-reply");
  if (finalCode == FTPS_REPLY_PENDING) {
    finalCode = ftpWaitFinalReply(*_transport, finalReader, FTPS_REPLY_TIMEOUT_MS);
  }

  if (finalCode < 0) {
    bytesRead = 0;
    return failLostControl(finalCode, reply, "final RETR reply", error, errorSize);
  }

  if (finalCode != 226 && finalCode != 250) {
    bytesRead = 0;
    return failWith(
        _lastError,
        transferFailureFor(finalCode, reply, FtpsError::FinalReplyFailed),
        error,
        errorSize,
        hasValue(reply) ? reply : "Final RETR reply was not successful.");
  }

  if (!endedCleanly) {
    // Without the TLS closing message a download that was cut short on its
    // way looks like one that is complete. Some servers never send the
    // message, so its absence alone is no failure: the server is asked for
    // the file's size over the control connection instead. A server that
    // cannot tell the size leaves the download accepted, as before.
    tracePhase("retrieve:size-check");
    code = ftpSendCommandWithArg(*_transport,
                                 "SIZE",
                                 remotePath,
                                 reply,
                                 sizeof(reply),
                                 error,
                                 errorSize);
    if (code < 0) {
      bytesRead = 0;
      return failLostControl(code, reply, "SIZE", error, errorSize);
    }

    size_t remoteBytes = 0;
    if (code == 213 && parseSizeReplyBytes(reply, remoteBytes) &&
        remoteBytes != bytesRead) {
      char message[128] = {};
      snprintf(message,
               sizeof(message),
               "The download ended without the TLS closing message after %lu of %lu bytes.",
               static_cast<unsigned long>(bytesRead),
               static_cast<unsigned long>(remoteBytes));
      bytesRead = 0;
      return failWith(_lastError, FtpsError::TransferFailed, error, errorSize, message);
    }
  }

  tracePhase("retrieve:done");
  _lastError = FtpsError::None;
  return true;
}

bool FtpsClient::isControlAlive(char *error, size_t errorSize) {
  clearError(error, errorSize);

  if (_transport == nullptr || !_connected) {
    failWith(_lastError, FtpsError::ConnectionFailed, error, errorSize,
             "Not connected.");
    return false;
  }

  tracePhase("control-check:noop");
  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  int code = ftpSendCommand(*_transport, "NOOP", reply, sizeof(reply));

  if (code < 0) {
    // Connection failed during NOOP
    tracePhase("control-check:failed");
    failLostControl(code, reply, "NOOP", error, errorSize);
    return false;
  }

  if (code != 200) {
    // Server rejected NOOP (unusual)
    tracePhase("control-check:rejected");
    _lastError = FtpsError::TransferFailed;
    if (error != nullptr && errorSize > 0) {
      snprintf(error, errorSize, "NOOP rejected with code %d: %s", code,
               hasValue(reply) ? reply : "unknown");
    }
    return false;
  }

  tracePhase("control-check:ok");
  _lastError = FtpsError::None;
  return true;
}

void FtpsClient::quit() {
  if (_transport == nullptr) {
    _connected = false;
    _lastError = FtpsError::None;
    return;
  }

  if (_connected) {
    tracePhase("quit:send");
    char reply[FTPS_REPLY_BUFFER_SIZE] = {};
    int code = ftpSendCommand(*_transport, "QUIT", reply, sizeof(reply));
    if (code != 221) {
      _lastError = FtpsError::QuitFailed;
    } else {
      _lastError = FtpsError::None;
    }
  }

  tracePhase("quit:close-all");
  _transport->closeAll();
  tracePhase("quit:done");
  _connected = false;
}

bool FtpsClient::discoverFingerprint(const char *host,
                                     uint16_t port,
                                     const char *tlsServerName,
                                     char *fingerprintOut,
                                     size_t fingerprintOutSize,
                                     char *error,
                                     size_t errorSize) {
  clearError(error, errorSize);
  if (fingerprintOut != nullptr && fingerprintOutSize > 0) {
    fingerprintOut[0] = '\0';
  }

  if (_transport == nullptr) {
    return failWith(
        _lastError,
        FtpsError::NetworkNotInitialized,
        error,
        errorSize,
        "FTPS transport not initialized. Call begin() first.");
  }
  if (!hasValue(host) || port == 0) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "host and port are required for discovery.");
  }
  if (fingerprintOut == nullptr || fingerprintOutSize < 65) {
    return failWith(
        _lastError,
        FtpsError::CertValidationFailed,
        error,
        errorSize,
        "fingerprint output buffer too small (need >= 65 bytes).");
  }

  // Make sure no stale connection is lingering.
  _transport->closeAll();
  _connected = false;

  FtpEndpoint endpoint;
  endpoint.host = host;
  endpoint.port = port;

  FtpTlsConfig tls;
  tls.securityMode = FtpTlsSecurityMode::ExplicitTls;
  // As in connect(): an IP address is not sent as SNI.
  if (hasValue(tlsServerName)) {
    tls.serverName = tlsServerName;
  } else if (!isIpLiteral(host)) {
    tls.serverName = host;
  }
  tls.pinnedFingerprint = nullptr;       // we are discovering it
  tls.rootCaPem = nullptr;
  tls.validateServerCert = false;        // accept any cert so we can read it

  tracePhase("discover:tcp-open");
  if (!_transport->connectControl(endpoint, tls, error, errorSize)) {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        hasValue(error) ? error : "TCP control connection failed.");
  }

  char reply[FTPS_REPLY_BUFFER_SIZE] = {};
  tracePhase("discover:banner");
  int code = ftpReadResponse(*_transport, reply, sizeof(reply));
  if (code != 220) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::BannerReadFailed,
        error,
        errorSize,
        hasValue(reply) ? reply : "Failed to read FTP banner.");
  }

  tracePhase("discover:auth-tls");
  code = ftpSendCommand(*_transport, "AUTH TLS", reply, sizeof(reply));
  if (code != 234 && code > 0) {
    code = ftpSendCommand(*_transport, "AUTH SSL", reply, sizeof(reply));
  }
  if (code != 234) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::AuthTlsRejected,
        error,
        errorSize,
        hasValue(reply) ? reply : "AUTH TLS was rejected by the server.");
  }

  tracePhase("discover:tls-handshake");
  if (!_transport->upgradeControlToTls(tls, error, errorSize)) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::ControlTlsHandshakeFailed,
        error,
        errorSize,
        hasValue(error) ? error : "Control-channel TLS handshake failed.");
  }

  tracePhase("discover:extract-fingerprint");
  if (!_transport->getPeerCertFingerprint(fingerprintOut, fingerprintOutSize)) {
    _transport->closeAll();
    return failWith(
        _lastError,
        FtpsError::CertValidationFailed,
        error,
        errorSize,
        "Could not extract peer certificate fingerprint.");
  }

  tracePhase("discover:done");
  _transport->closeAll();
  _lastError = FtpsError::None;
  return true;
}

void FtpsClient::setReconnectBetweenStores(bool enabled) {
  _reconnectBetweenStores = enabled;
}

bool FtpsClient::reconnect(char *error, size_t errorSize) {
  tracePhase("reconnect:entry");
  clearError(error, errorSize);

  if (_transport == nullptr) {
    return failWith(
        _lastError,
        FtpsError::NetworkNotInitialized,
        error,
        errorSize,
        "Call begin() before reconnect().");
  }

  // Snapshot the active configuration on the stack BEFORE closeAll/connect
  // touch _activeConfig and the _active* buffers (connect() clears them).
  char snapHost[kMaxHostLen];
  char snapUser[kMaxUserLen];
  char snapPass[kMaxPasswordLen];
  char snapTls[kMaxTlsServerNameLen];
  char snapFp[sizeof(_normalizedFingerprint)];
  copyStringToBuffer(_activeHost, snapHost, sizeof(snapHost));
  copyStringToBuffer(_activeUser, snapUser, sizeof(snapUser));
  copyStringToBuffer(_activePassword, snapPass, sizeof(snapPass));
  copyStringToBuffer(_activeTlsServerName, snapTls, sizeof(snapTls));
  copyStringToBuffer(_normalizedFingerprint, snapFp, sizeof(snapFp));

  uint16_t snapPort = _activeConfig.port;
  FtpsTrustMode snapTrust = _activeConfig.trustMode;
  bool snapValidate = _activeConfig.validateServerCert;

  if (snapHost[0] == '\0') {
    return failWith(
        _lastError,
        FtpsError::ConnectionFailed,
        error,
        errorSize,
        "reconnect() called with no cached host. Call connect() first.");
  }

  // Force-close all sockets without QUIT — the control channel may already
  // be in a zombie state, so trying to send QUIT could block.
  tracePhase("reconnect:close-all");
  _transport->closeAll();
  _connected = false;

  FtpsServerConfig fresh = {};
  fresh.host = snapHost;
  fresh.port = snapPort;
  fresh.user = snapUser;
  fresh.password = snapPass;
  fresh.tlsServerName = (snapTls[0] != '\0') ? snapTls : nullptr;
  fresh.trustMode = snapTrust;
  fresh.fingerprint = (snapFp[0] != '\0') ? snapFp : nullptr;
  // The stored root CA is handed back in as it is; connect() leaves it in
  // place (it is too large to snapshot on the stack like the fields above).
  fresh.rootCaPem = (snapTrust == FtpsTrustMode::ImportedCert) ? _activeRootCaPem : nullptr;
  fresh.validateServerCert = snapValidate;

  tracePhase("reconnect:connect");
  bool ok = connect(fresh, error, errorSize);
  tracePhase(ok ? "reconnect:done" : "reconnect:fail");
  return ok;
}

FtpsError FtpsClient::lastError() const {
  return _lastError;
}

int FtpsClient::lastNsapiError() const {
  return _transport != nullptr ? _transport->getLastNsapiError() : 0;
}
