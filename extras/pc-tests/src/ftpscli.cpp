// SPDX-License-Identifier: CC0-1.0
// Test driver for FTPSclientOPTA on a PC (see ../README.md). Runs a list of commands
// against one server and prints one line per command with the library's
// answer, error code, what ftpsIsSessionDead() makes of that code,
// socket-layer code, time taken, progress pulses seen and the longest
// stretch without one, and the sockets left open.
//
//   ftpscli [--host H] [--port N] [--user U] [--pass P] [--fp HEX | --pem FILE]
//           [--sni NAME] [--trace] COMMAND...
//
// Commands, run in the order given:
//   begin | connect | discover | alive | reconnect | quit
//   nonet                     begin() without a network (it is refused)
//   mkd DIR | rmd DIR | dele PATH | size PATH | rename FROM TO
//   store PATH BYTES          upload BYTES bytes of a fixed pattern
//   retr PATH BUFFER          download into a buffer of BUFFER bytes
//   list PATH BUFFER          list into a buffer of BUFFER bytes
//   rbs 0|1                   setReconnectBetweenStores()
//   sleep MS
//   host|port|user|pass|fp|sni VALUE   change a setting for the next connect
//   shim KNOB VALUE           a knob of the socket stand-in (shim/shim_control.h)
// The exit code is 1 when a command failed.
#include "Arduino.h"
#include "FtpsClient.h"
#include "netsocket/NetworkInterface.h"
#include "shim_control.h"

#include <string>
#include <unistd.h>
#include <vector>

extern int g_shim_trace;

static int g_pulses = 0;
static long long g_last_pulse_us = 0;
static long long g_max_gap_us = 0;
static int g_trace = 0;

static void progressHook() {
  long long now = shim_now_us();
  if (now - g_last_pulse_us > g_max_gap_us) {
    g_max_gap_us = now - g_last_pulse_us;
  }
  g_last_pulse_us = now;
  g_pulses++;
}

// FTPSCLI_TRACE_COST_US: the time one trace call takes, as a stand-in for the
// sketch's trace callback on the Opta (serial print and a RAM buffer). The
// library traces three phases between an upload's last write and the TLS
// closing message, so this decides how long the send buffer has to drain.
static long g_trace_cost_us = 0;

static void traceHook(const char *phase) {
  if (g_trace) {
    fprintf(stderr, "    [%8lu ms] %s\n", millis(), phase);
  }
  if (g_trace_cost_us > 0) {
    long long until = shim_now_us() + g_trace_cost_us;
    while (shim_now_us() < until) {
    }
  }
}

static const char *errName(FtpsError e) {
  switch (e) {
    case FtpsError::None: return "None";
    case FtpsError::NetworkNotInitialized: return "NetworkNotInitialized";
    case FtpsError::BannerReadFailed: return "BannerReadFailed";
    case FtpsError::PbszRejected: return "PbszRejected";
    case FtpsError::ProtPRejected: return "ProtPRejected";
    case FtpsError::TypeRejected: return "TypeRejected";
    case FtpsError::PasvParseFailed: return "PasvParseFailed";
    case FtpsError::DataConnectionFailed: return "DataConnectionFailed";
    case FtpsError::QuitFailed: return "QuitFailed";
    case FtpsError::AuthTlsRejected: return "AuthTlsRejected";
    case FtpsError::ControlTlsHandshakeFailed: return "ControlTlsHandshakeFailed";
    case FtpsError::CertValidationFailed: return "CertValidationFailed";
    case FtpsError::DataTlsHandshakeFailed: return "DataTlsHandshakeFailed";
    case FtpsError::SessionReuseRequired: return "SessionReuseRequired";
    case FtpsError::LoginRejected: return "LoginRejected";
    case FtpsError::TransferFailed: return "TransferFailed";
    case FtpsError::FinalReplyFailed: return "FinalReplyFailed";
    case FtpsError::PassiveModeRejected: return "PassiveModeRejected";
    case FtpsError::ConnectionFailed: return "ConnectionFailed";
    case FtpsError::DirectoryCreateFailed: return "DirectoryCreateFailed";
    case FtpsError::SizeQueryFailed: return "SizeQueryFailed";
    case FtpsError::ListFailed: return "ListFailed";
    case FtpsError::DeleteFailed: return "DeleteFailed";
    case FtpsError::RenameFailed: return "RenameFailed";
    case FtpsError::DirectoryRemoveFailed: return "DirectoryRemoveFailed";
    default: return "?";
  }
}

static uint32_t fnv(const uint8_t *p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) {
    h = (h ^ p[i]) * 16777619u;
  }
  return h;
}

static void fill(std::vector<uint8_t> &buf, size_t n, unsigned seed) {
  buf.resize(n);
  uint32_t x = 0x9E3779B9u ^ (seed * 2654435761u);
  for (size_t i = 0; i < n; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    buf[i] = (uint8_t)(x >> 11);
  }
}

static std::string readFile(const char *path) {
  std::string out;
  FILE *f = fopen(path, "rb");
  if (f == NULL) {
    return out;
  }
  char tmp[4096];
  size_t n;
  while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) {
    out.append(tmp, n);
  }
  fclose(f);
  return out;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  std::string host = "127.0.0.1", user = "ftptest", pass = "secret", fp, pem, sni;
  int port = 2121;
  bool validate = true;
  FtpsTrustMode mode = FtpsTrustMode::Fingerprint;
  int i = 1;
  for (; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--host" && i + 1 < argc) host = argv[++i];
    else if (a == "--port" && i + 1 < argc) port = atoi(argv[++i]);
    else if (a == "--user" && i + 1 < argc) user = argv[++i];
    else if (a == "--pass" && i + 1 < argc) pass = argv[++i];
    else if (a == "--fp" && i + 1 < argc) fp = argv[++i];
    else if (a == "--pem" && i + 1 < argc) { pem = readFile(argv[++i]); mode = FtpsTrustMode::ImportedCert; }
    else if (a == "--sni" && i + 1 < argc) sni = argv[++i];
    else if (a == "--novalidate") validate = false;
    else if (a == "--trace") g_trace = 1;
    else if (a == "--mbedtrace") g_shim_trace = 1;
    else break;
  }

  FtpsClient client;
  char err[256];
  err[0] = '\0';
  setFtpsClientProgressHook(progressHook);
  if (const char *cost = getenv("FTPSCLI_TRACE_COST_US")) {
    g_trace_cost_us = atol(cost);
  }
  client.setTraceCallback(traceHook);
  bool begun = false;
  int failures = 0;

  for (; i < argc; ++i) {
    std::string c = argv[i];
    std::string shown = c;
    bool ok = true;
    bool isOp = true;
    std::string extra;
    err[0] = '\0';
    g_pulses = 0;
    g_max_gap_us = 0;
    long long t0 = shim_now_us();
    g_last_pulse_us = t0;

    if (c == "shim" && i + 2 < argc) {
      std::string k = argv[++i];
      long v = atol(argv[++i]);
      if (k == "sndbuf") g_shim.sndbuf = (int)v;
      else if (k == "rtt_us") g_shim.rtt_us = (int)v;
      else if (k == "socket_max") g_shim.socket_max = (int)v;
      else if (k == "other") g_shim.other_sockets_in_use = (int)v;
      else if (k == "dns_fail") g_shim.dns_fail = (int)v;
      else if (k == "dns_delay_ms") g_shim.dns_delay_ms = (int)v;
      else if (k == "close_wait_ms") g_shim.close_wait_ms = (int)v;
      else if (k == "connect_abort_ms") g_shim.connect_abort_ms = (int)v;
      else if (k == "recv_chunk") g_shim.recv_chunk = (int)v;
      else if (k == "millis_offset") g_shim.millis_offset = (unsigned long)v;
      else if (k == "blackhole") g_shim.blackhole_after_calls = v;
      else if (k == "kill_data_after") g_shim.kill_data_after = v;
      else if (k == "dns_dead_ms") g_shim.dns_dead_ms = (int)v;
      else if (k == "kernel_sndbuf") g_shim.kernel_sndbuf = (int)v;
      else if (k == "recv_cost_us") g_shim.recv_cost_us = (int)v;
      else { fprintf(stderr, "unknown shim knob %s\n", k.c_str()); return 2; }
      continue;
    } else if (c == "host" && i + 1 < argc) { host = argv[++i]; continue;
    } else if (c == "port" && i + 1 < argc) { port = atoi(argv[++i]); continue;
    } else if (c == "user" && i + 1 < argc) { user = argv[++i]; continue;
    } else if (c == "pass" && i + 1 < argc) { pass = argv[++i]; continue;
    } else if (c == "fp" && i + 1 < argc) { fp = argv[++i]; continue;
    } else if (c == "sni" && i + 1 < argc) { sni = argv[++i]; if (sni == "-") sni.clear(); continue;
    } else if (c == "sleep" && i + 1 < argc) { usleep(atoi(argv[++i]) * 1000); continue;
    } else if (c == "begin") {
      ok = client.begin(NetworkInterface::get_default_instance(), err, sizeof(err));
      begun = ok;
    } else if (c == "nonet") {
      // refused for its argument: the client stays as it was, a session included
      ok = client.begin(nullptr, err, sizeof(err));
    } else if (c == "connect") {
      if (!begun) {
        client.begin(NetworkInterface::get_default_instance(), err, sizeof(err));
        begun = true;
      }
      FtpsServerConfig cfg;
      cfg.host = host.c_str();
      cfg.port = (uint16_t)port;
      cfg.user = user.c_str();
      cfg.password = pass.c_str();
      cfg.tlsServerName = sni.empty() ? nullptr : sni.c_str();
      cfg.trustMode = mode;
      cfg.fingerprint = fp.empty() ? nullptr : fp.c_str();
      cfg.rootCaPem = pem.empty() ? nullptr : pem.c_str();
      cfg.validateServerCert = validate;
      ok = client.connect(cfg, err, sizeof(err));
    } else if (c == "discover") {
      if (!begun) {
        client.begin(NetworkInterface::get_default_instance(), err, sizeof(err));
        begun = true;
      }
      char out[80];
      out[0] = '\0';
      ok = client.discoverFingerprint(host.c_str(), (uint16_t)port, sni.empty() ? nullptr : sni.c_str(),
                                      out, sizeof(out), err, sizeof(err));
      extra = std::string(" fp=") + out;
      if (ok) {
        fp = out;
      }
    } else if (c == "mkd" && i + 1 < argc) {
      shown += std::string(" ") + argv[i + 1];
      ok = client.mkd(argv[++i], err, sizeof(err));
    } else if (c == "size" && i + 1 < argc) {
      shown += std::string(" ") + argv[i + 1];
      size_t n = 0;
      ok = client.size(argv[++i], n, err, sizeof(err));
      extra = " bytes=" + std::to_string(n);
    } else if (c == "list" && i + 2 < argc) {
      shown += std::string(" ") + argv[i + 1] + " " + argv[i + 2];
      const char *path = argv[++i];
      size_t cap = (size_t)atol(argv[++i]);
      std::vector<char> buf(cap + 1, 0x55);
      size_t n = 12345678;
      ok = client.list(path, &buf[0], cap, n, err, sizeof(err));
      extra = " bytesRead=" + std::to_string(n);
      if (ok && g_trace) {
        fprintf(stderr, "%.*s\n", (int)n, &buf[0]);
      }
      if (buf[cap] != 0x55) {
        // the call wrote past the buffer it was given: a failed step, whatever it returned
        extra += " OVERRUN";
        ok = false;
      }
    } else if (c == "dele" && i + 1 < argc) {
      shown += std::string(" ") + argv[i + 1];
      ok = client.dele(argv[++i], err, sizeof(err));
    } else if (c == "rmd" && i + 1 < argc) {
      shown += std::string(" ") + argv[i + 1];
      ok = client.rmd(argv[++i], err, sizeof(err));
    } else if (c == "rename" && i + 2 < argc) {
      shown += std::string(" ") + argv[i + 1] + " " + argv[i + 2];
      const char *a = argv[++i];
      const char *b = argv[++i];
      ok = client.rename(a, b, err, sizeof(err));
    } else if (c == "store" && i + 2 < argc) {
      shown += std::string(" ") + argv[i + 1] + " " + argv[i + 2];
      const char *path = argv[++i];
      size_t n = (size_t)atol(argv[++i]);
      std::vector<uint8_t> buf;
      fill(buf, n, (unsigned)n);
      ok = client.store(path, n ? &buf[0] : (const uint8_t *)"", n, err, sizeof(err));
      char tmp[32];
      snprintf(tmp, sizeof(tmp), " sum=%08x", fnv(n ? &buf[0] : (const uint8_t *)"", n));
      extra = tmp;
    } else if (c == "retr" && i + 2 < argc) {
      shown += std::string(" ") + argv[i + 1] + " " + argv[i + 2];
      const char *path = argv[++i];
      size_t cap = (size_t)atol(argv[++i]);
      std::vector<uint8_t> buf(cap + 1, 0x55);
      size_t n = 12345678;
      ok = client.retrieve(path, &buf[0], cap, n, err, sizeof(err));
      char tmp[64];
      snprintf(tmp, sizeof(tmp), " bytesRead=%lu sum=%08x", (unsigned long)n, (n <= cap) ? fnv(&buf[0], n) : 0u);
      extra = tmp;
      if (buf[cap] != 0x55) {
        // the call wrote past the buffer it was given: a failed step, whatever it returned
        extra += " OVERRUN";
        ok = false;
      }
    } else if (c == "alive") {
      ok = client.isControlAlive(err, sizeof(err));
    } else if (c == "reconnect") {
      ok = client.reconnect(err, sizeof(err));
    } else if (c == "rbs" && i + 1 < argc) {
      client.setReconnectBetweenStores(atoi(argv[++i]) != 0);
      continue;
    } else if (c == "quit") {
      // quit() returns nothing. A QUIT that the server refused or did not
      // answer is told through lastError() alone, and is a failed step here.
      client.quit();
      ok = (client.lastError() != FtpsError::QuitFailed);
    } else {
      fprintf(stderr, "unknown command or missing argument: %s\n", c.c_str());
      return 2;
    }

    long long t1 = shim_now_us();
    if (t1 - g_last_pulse_us > g_max_gap_us) {
      g_max_gap_us = t1 - g_last_pulse_us;
    }
    if (isOp) {
      if (!ok) {
        failures++;
      }
      // a path under test may hold a line break: keep the result on one line
      for (size_t k = 0; k < shown.size(); ++k) {
        if ((unsigned char)shown[k] < 0x20) {
          shown[k] = '?';
        }
      }
      // dead= is what ftpsIsSessionDead() makes of the code, live= the sockets
      // that are open after the step: the runner holds the two against each
      // other for every step that failed (regress.py, out_of_keeping()).
      printf("%-28s => %s err=%s dead=%d nsapi=%d ms=%lld pulses=%d maxgap_ms=%lld live=%d objs=%d phase=%s%s msg=\"%s\"\n",
             shown.c_str(), ok ? "ok  " : "FAIL", errName(client.lastError()),
             ftpsIsSessionDead(client.lastError()) ? 1 : 0, client.lastNsapiError(),
             (t1 - t0) / 1000, g_pulses, g_max_gap_us / 1000, g_shim_stats.sockets_live,
             g_shim_stats.objects_live, client.lastPhase(), extra.c_str(), err);
    }
  }
  printf("end: failures=%d opens=%d closes=%d live=%d max_live=%d refused=%d fin=%d close_wait_ms=%lld model_blocks=%d partial=%d dns=%d io_calls=%ld dead=%d killed=%d kernel_full=%d\n",
         failures, g_shim_stats.opens, g_shim_stats.closes, g_shim_stats.sockets_live, g_shim_stats.sockets_live_max,
         g_shim_stats.open_refused, g_shim_stats.fin_sent, g_shim_stats.close_wait_us / 1000,
         g_shim_stats.model_blocks, g_shim_stats.model_partial_writes, g_shim_stats.dns_queries,
         g_shim_stats.io_calls, g_shim_stats.blackholed, g_shim_stats.killed, g_shim_stats.kernel_full);
  return failures ? 1 : 0;
}
