// SPDX-License-Identifier: CC0-1.0
// PC stand-in for the parts of Arduino and Mbed OS that FTPSclientOPTA and
// Mbed's TLSSocketWrapper sit on. The TCP layer is the Linux kernel; the
// behaviour seen by the caller follows what mbed-os 6.17 (TCPSocket.cpp,
// InternetSocket.cpp, LWIPStack.cpp, lwip_tools.cpp) does on the Opta:
//   * send/recv never block inside the stack; the socket waits on its event
//     flags for up to its timeout and answers NSAPI_ERROR_WOULD_BLOCK after;
//   * connect blocks inside the stack until it is through or given up;
//   * close sends FIN and waits up to TCP_CLOSE_TIMEOUT for an answer;
//   * four sockets at most (MBED_CONF_LWIP_SOCKET_MAX);
//   * optional model of the Opta's 1,072 byte TCP send buffer (SHIM_SNDBUF):
//     bytes count as acknowledged SHIM_RTT_US after they were written, a
//     write takes what fits, and the writer is woken only when the buffer is
//     empty again (TCP_SNDLOWAT works out at TCP_SND_BUF - 1 on the Opta).
// The stand-in adds no wait of its own to these. Where the kernel has no room
// for a write, the caller is told NSAPI_ERROR_WOULD_BLOCK, as LWIP tells it,
// and how long to wait is the caller's affair.
#include "Arduino.h"
#include "netsocket/TCPSocket.h"
#include "netsocket/NetworkInterface.h"
#include "rtos/EventFlags.h"
#include "shim_control.h"

#include <algorithm>
#include <vector>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int g_shim_trace = 0;
ShimConfig g_shim;
ShimStats g_shim_stats;

static std::vector<TCPSocket *> g_socks;
static int g_open_index = 0;

static bool shim_link_dead() {
    if (g_shim.blackhole_after_calls > 0 && g_shim_stats.io_calls > g_shim.blackhole_after_calls) {
        g_shim_stats.blackholed = 1;
        return true;
    }
    return false;
}
static bool shim_count_call() {
    g_shim_stats.io_calls++;
    return shim_link_dead();
}

bool TCPSocket::shim_wants_pollin() const { return _fd >= 0 && _armed && !g_shim_stats.blackholed; }
bool TCPSocket::shim_wants_pollout() const { return _fd >= 0 && _armed && _kernel_full && !g_shim_stats.blackholed; }

long long shim_now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static long long g_start_us = shim_now_us();

unsigned long millis() {
    return (unsigned long)((shim_now_us() - g_start_us) / 1000) + g_shim.millis_offset;
}

void delay(unsigned long ms) {
    g_shim_stats.delay_ms += ms;
    usleep((useconds_t)ms * 1000);
}

extern "C" void mbed_assert_internal(const char *expr, const char *file, int line) {
    fprintf(stderr, "MBED_ASSERT failed: %s (%s:%d)\n", expr, file, line);
    abort();
}

extern "C" int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f == NULL) {
        return -1;
    }
    size_t n = fread(output, 1, len, f);
    fclose(f);
    *olen = n;
    return 0;
}

// ---------------------------------------------------------------- pump
static void shim_pump(long long timeout_us) {
    std::vector<struct pollfd> pfds;
    std::vector<TCPSocket *> owners;
    long long now = shim_now_us();
    long long wake = -1;
    for (size_t i = 0; i < g_socks.size(); ++i) {
        TCPSocket *s = g_socks[i];
        short ev = 0;
        if (s->shim_wants_pollin()) {
            ev |= POLLIN;
        }
        if (s->shim_wants_pollout()) {
            ev |= POLLOUT;
        }
        long long mw = s->shim_model_wake_us();
        if (mw >= 0 && (wake < 0 || mw < wake)) {
            wake = mw;
        }
        if (ev != 0) {
            struct pollfd p;
            p.fd = s->shim_fd();
            p.events = ev;
            p.revents = 0;
            pfds.push_back(p);
            owners.push_back(s);
        }
    }
    long long t = timeout_us;
    if (wake >= 0) {
        long long d = wake - now;
        if (d < 0) {
            d = 0;
        }
        if (d < t) {
            t = d;
        }
    }
    struct timespec ts;
    ts.tv_sec = t / 1000000LL;
    ts.tv_nsec = (t % 1000000LL) * 1000;
    int n = ppoll(pfds.empty() ? NULL : &pfds[0], pfds.size(), &ts, NULL);
    if (n > 0) {
        for (size_t i = 0; i < pfds.size(); ++i) {
            if (pfds[i].revents != 0) {
                owners[i]->shim_event();
            }
        }
    }
    now = shim_now_us();
    std::vector<TCPSocket *> copy(g_socks);
    for (size_t i = 0; i < copy.size(); ++i) {
        long long mw = copy[i]->shim_model_wake_us();
        if (mw >= 0 && mw <= now) {
            copy[i]->shim_event();
        }
    }
}

uint32_t rtos::EventFlags::wait_any(uint32_t flags, uint32_t millisec, bool clear) {
    long long deadline = (millisec == osWaitForever) ? -1 : shim_now_us() + (long long)millisec * 1000LL;
    for (;;) {
        uint32_t hit = _flags & flags;
        if (hit != 0) {
            if (clear) {
                _flags &= ~hit;
            }
            return hit;
        }
        long long remain = 1000000LL;
        if (deadline >= 0) {
            remain = deadline - shim_now_us();
            if (remain <= 0) {
                return osFlagsErrorTimeout;
            }
        }
        shim_pump(remain);
    }
}

// ---------------------------------------------------------------- DNS
nsapi_error_t NetworkInterface::gethostbyname(const char *host, SocketAddress *address,
                                              nsapi_version_t version, const char *interface_name) {
    (void)version;
    (void)interface_name;
    if (host == NULL || host[0] == '\0') {
        return NSAPI_ERROR_PARAMETER;
    }
    if (address->set_ip_address(host)) {
        return NSAPI_ERROR_OK;
    }
    g_shim_stats.dns_queries++;
    if (shim_link_dead()) {
        usleep((useconds_t)g_shim.dns_dead_ms * 1000);
        return NSAPI_ERROR_DNS_FAILURE;
    }
    if (g_shim.dns_delay_ms > 0) {
        usleep((useconds_t)g_shim.dns_delay_ms * 1000);
    }
    if (g_shim.dns_fail) {
        return NSAPI_ERROR_DNS_FAILURE;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || res == NULL) {
        return NSAPI_ERROR_DNS_FAILURE;
    }
    struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
    address->set_ip_bytes(&sin->sin_addr, NSAPI_IPv4);
    freeaddrinfo(res);
    return NSAPI_ERROR_OK;
}

NetworkInterface *NetworkInterface::get_default_instance() {
    static NetworkInterface iface;
    return &iface;
}

// ---------------------------------------------------------------- TCPSocket
TCPSocket::TCPSocket()
    : _fd(-1), _open(false), _timeout(osWaitForever), _armed(false), _kernel_full(false), _model_blocked(false),
      _index(0), _sent(0), _dead_queued(0) {
    g_shim_stats.objects_live++;
}

TCPSocket::~TCPSocket() {
    close();
    g_shim_stats.objects_live--;
}

nsapi_error_t TCPSocket::open(NetworkInterface *net) {
    if (_open || net == NULL) {
        return NSAPI_ERROR_PARAMETER;
    }
    if (g_shim_stats.sockets_live + g_shim.other_sockets_in_use >= g_shim.socket_max) {
        g_shim_stats.open_refused++;
        return NSAPI_ERROR_NO_SOCKET;
    }
    _fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (_fd < 0) {
        return NSAPI_ERROR_NO_SOCKET;
    }
    if (g_shim.kernel_sndbuf > 0) {
        int bytes = g_shim.kernel_sndbuf;
        ::setsockopt(_fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes));
    }
    _open = true;
    if (g_shim_stats.sockets_live == 0) {
        g_open_index = 0;
    }
    _index = ++g_open_index;
    _sent = 0;
    _dead_queued = 0;
    _armed = false;
    _kernel_full = false;
    _model_blocked = false;
    _unacked.clear();
    _remote_peer = SocketAddress();
    g_socks.push_back(this);
    g_shim_stats.opens++;
    g_shim_stats.sockets_live++;
    if (g_shim_stats.sockets_live > g_shim_stats.sockets_live_max) {
        g_shim_stats.sockets_live_max = g_shim_stats.sockets_live;
    }
    return NSAPI_ERROR_OK;
}

nsapi_error_t TCPSocket::close() {
    if (!_open) {
        return NSAPI_ERROR_NO_SOCKET;
    }
    if (_fd >= 0) {
        // LWIP::socket_close(): in ESTABLISHED, send FIN and wait up to
        // TCP_CLOSE_TIMEOUT for a receive event, then delete the connection.
        struct pollfd p;
        p.fd = _fd;
        p.events = POLLIN | POLLRDHUP;
        p.revents = 0;
        bool connected = (bool)_remote_peer;
        bool peer_closed = (poll(&p, 1, 0) > 0) && (p.revents & (POLLRDHUP | POLLHUP | POLLERR));
        if (connected && g_shim_stats.blackholed) {
            usleep((useconds_t)g_shim.close_wait_ms * 1000); // FIN never answered
            g_shim_stats.close_wait_us += (long long)g_shim.close_wait_ms * 1000;
            struct linger lg;
            lg.l_onoff = 1;
            lg.l_linger = 0;
            ::setsockopt(_fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        } else if (connected && !peer_closed) {
            long long t0 = shim_now_us();
            ::shutdown(_fd, SHUT_WR);
            g_shim_stats.fin_sent++;
            std::vector<struct pollfd> pfds;
            for (size_t i = 0; i < g_socks.size(); ++i) {
                struct pollfd q;
                q.fd = g_socks[i]->_fd;
                q.events = (g_socks[i] == this) ? (POLLIN | POLLRDHUP) : POLLIN;
                q.revents = 0;
                if (q.fd >= 0) {
                    pfds.push_back(q);
                }
            }
            poll(&pfds[0], pfds.size(), g_shim.close_wait_ms);
            g_shim_stats.close_wait_us += shim_now_us() - t0;
        }
        ::close(_fd);
        _fd = -1;
    }
    _open = false;
    g_socks.erase(std::remove(g_socks.begin(), g_socks.end(), this), g_socks.end());
    g_shim_stats.closes++;
    g_shim_stats.sockets_live--;
    _event_flag.set(READ_FLAG | WRITE_FLAG);
    return NSAPI_ERROR_OK;
}

nsapi_error_t TCPSocket::connect(const SocketAddress &address) {
    if (_fd < 0) {
        return NSAPI_ERROR_NO_SOCKET;
    }
    _armed = true;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(address.get_port());
    if (address.get_ip_version() != NSAPI_IPv4) {
        return NSAPI_ERROR_PARAMETER;
    }
    memcpy(&sin.sin_addr, address.get_ip_bytes(), 4);
    g_shim_stats.connects++;
    long long t0 = shim_now_us();
    if (shim_count_call()) {
        usleep((useconds_t)g_shim.connect_abort_ms * 1000);
        g_shim_stats.connect_us += shim_now_us() - t0;
        return NSAPI_ERROR_NO_CONNECTION;
    }
    int rc = ::connect(_fd, (struct sockaddr *)&sin, sizeof(sin));
    nsapi_error_t ret = NSAPI_ERROR_OK;
    if (rc != 0) {
        if (errno == EINPROGRESS) {
            // LWIP::socket_connect() blocks in netconn_connect() whatever the
            // socket's timeout is; an unanswered SYN is given up after
            // TCP_SYNMAXRTX resends, 3 s apart (about 21 s on the Opta).
            struct pollfd p;
            p.fd = _fd;
            p.events = POLLOUT;
            p.revents = 0;
            int n = poll(&p, 1, g_shim.connect_abort_ms);
            if (n <= 0) {
                ret = NSAPI_ERROR_NO_CONNECTION; // ERR_ABRT
            } else {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                ::getsockopt(_fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                if (soerr == 0) {
                    ret = NSAPI_ERROR_OK;
                } else if (soerr == ENETUNREACH || soerr == EHOSTUNREACH) {
                    ret = NSAPI_ERROR_WOULD_BLOCK; // ERR_RTE
                } else {
                    ret = NSAPI_ERROR_NO_CONNECTION; // ERR_RST
                }
            }
        } else if (errno == ENETUNREACH || errno == EHOSTUNREACH) {
            ret = NSAPI_ERROR_WOULD_BLOCK;
        } else if (errno == EISCONN) {
            ret = NSAPI_ERROR_IS_CONNECTED;
        } else {
            ret = NSAPI_ERROR_NO_CONNECTION;
        }
    }
    g_shim_stats.connect_us += shim_now_us() - t0;
    if (ret == NSAPI_ERROR_OK) {
        _remote_peer = address;
    }
    return ret;
}

void TCPSocket::model_expire(long long now_us) {
    while (!_unacked.empty() && _unacked.front().first + g_shim.rtt_us <= now_us) {
        _unacked.pop_front();
    }
}

long long TCPSocket::shim_model_wake_us() {
    if (_fd < 0 || !_model_blocked || !_armed || g_shim.sndbuf <= 0) {
        return -1;
    }
    if (_unacked.empty()) {
        return 0;
    }
    return _unacked.back().first + g_shim.rtt_us;
}

nsapi_size_or_error_t TCPSocket::stack_send(const void *data, nsapi_size_t size) {
    nsapi_size_t want = size;
    if (shim_count_call()) {
        // dead link: the stack takes what its send buffer holds, nothing is acknowledged
        unsigned cap = (g_shim.sndbuf > 0) ? (unsigned)g_shim.sndbuf : 1072u;
        unsigned used = _dead_queued;
        for (size_t i = 0; i < _unacked.size(); ++i) {
            used += _unacked[i].second;
        }
        if (used >= cap) {
            return NSAPI_ERROR_WOULD_BLOCK;
        }
        unsigned take = cap - used;
        if (take > size) {
            take = (unsigned)size;
        }
        _dead_queued += take;
        return (nsapi_size_or_error_t)take;
    }
    if (g_shim.kill_data_after > 0 && _index >= 2 && (long)_sent >= g_shim.kill_data_after) {
        struct linger lg;
        lg.l_onoff = 1;
        lg.l_linger = 0;
        ::setsockopt(_fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        ::close(_fd);
        _fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0); // keep a dead handle
        g_shim_stats.killed++;
        return NSAPI_ERROR_NO_CONNECTION;
    }
    if (g_shim.kill_data_after > 0 && _index >= 2 && (long)(_sent + want) > g_shim.kill_data_after) {
        want = (nsapi_size_t)(g_shim.kill_data_after - (long)_sent);
    }
    if (g_shim.sndbuf > 0) {
        long long now = shim_now_us();
        model_expire(now);
        unsigned used = 0;
        for (size_t i = 0; i < _unacked.size(); ++i) {
            used += _unacked[i].second;
        }
        unsigned space = (used >= (unsigned)g_shim.sndbuf) ? 0 : (unsigned)g_shim.sndbuf - used;
        if (space == 0) {
            _model_blocked = true;
            g_shim_stats.model_blocks++;
            return NSAPI_ERROR_WOULD_BLOCK;
        }
        if (want > space) {
            want = space;
            g_shim_stats.model_partial_writes++;
        }
    }
    nsapi_size_t done = 0;
    while (done < want) {
        ssize_t n = ::send(_fd, (const char *)data + done, want - done, MSG_NOSIGNAL);
        if (n > 0) {
            done += (nsapi_size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // The peer does not read and the kernel's buffers are full. With the model on or
            // off, the answer is LWIP's: what was taken so far, or "would block". Waiting here
            // for the kernel would keep the caller from its own time limit and progress hook
            // for as long as the peer reads nothing.
            g_shim_stats.kernel_full++;
            if (done > 0) {
                break;
            }
            _kernel_full = true;
            return NSAPI_ERROR_WOULD_BLOCK;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (done > 0) {
            break;
        }
        return NSAPI_ERROR_NO_CONNECTION;
    }
    _kernel_full = false;
    if (g_shim.sndbuf > 0 && done > 0) {
        _unacked.push_back(std::make_pair(shim_now_us(), (unsigned)done));
        _model_blocked = false;
    }
    g_shim_stats.bytes_sent += done;
    _sent += done;
    return (nsapi_size_or_error_t)done;
}

nsapi_size_or_error_t TCPSocket::stack_recv(void *data, nsapi_size_t size) {
    if (shim_count_call()) {
        return NSAPI_ERROR_WOULD_BLOCK;
    }
    if (g_shim.recv_chunk > 0 && size > (nsapi_size_t)g_shim.recv_chunk) {
        size = (nsapi_size_t)g_shim.recv_chunk;
    }
    for (;;) {
        ssize_t n = ::recv(_fd, data, size, 0);
        if (n >= 0) {
            if (n > 0 && g_shim.recv_cost_us > 0) {
                usleep((useconds_t)g_shim.recv_cost_us);
            }
            g_shim_stats.bytes_received += (unsigned long long)n;
            return (nsapi_size_or_error_t)n; // 0: closed by the peer (ERR_CLSD maps to 0)
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return NSAPI_ERROR_WOULD_BLOCK;
        }
        return NSAPI_ERROR_NO_CONNECTION; // ERR_RST / ERR_ABRT
    }
}

nsapi_size_or_error_t TCPSocket::send(const void *data, nsapi_size_t size) {
    const uint8_t *data_ptr = static_cast<const uint8_t *>(data);
    nsapi_size_or_error_t ret;
    nsapi_size_t written = 0;
    while (true) {
        if (_fd < 0) {
            ret = NSAPI_ERROR_NO_SOCKET;
            break;
        }
        _armed = true;
        ret = stack_send(data_ptr + written, size - written);
        if (ret >= 0) {
            written += ret;
            if (written >= size) {
                break;
            }
        }
        if (_timeout == 0) {
            break;
        } else if (ret == NSAPI_ERROR_WOULD_BLOCK) {
            uint32_t flag = _event_flag.wait_any(WRITE_FLAG, _timeout);
            if (flag & osFlagsError) {
                break;
            }
        } else if (ret < 0) {
            break;
        }
    }
    if (ret <= 0 && ret != NSAPI_ERROR_WOULD_BLOCK) {
        return ret;
    } else if (written == 0) {
        return NSAPI_ERROR_WOULD_BLOCK;
    } else {
        return written;
    }
}

nsapi_size_or_error_t TCPSocket::recv(void *data, nsapi_size_t size) {
    nsapi_size_or_error_t ret;
    while (true) {
        if (_fd < 0) {
            ret = NSAPI_ERROR_NO_SOCKET;
            break;
        }
        _armed = true;
        ret = stack_recv(data, size);
        if ((_timeout == 0) || (ret != NSAPI_ERROR_WOULD_BLOCK)) {
            break;
        } else {
            uint32_t flag = _event_flag.wait_any(READ_FLAG, _timeout);
            if (flag & osFlagsError) {
                ret = NSAPI_ERROR_WOULD_BLOCK;
                break;
            }
        }
    }
    return ret;
}

void TCPSocket::shim_event() {
    _event_flag.set(READ_FLAG | WRITE_FLAG);
    _model_blocked = false;
    if (_armed) {
        _armed = false;
        if (_callback) {
            _callback();
        }
    }
}

nsapi_size_or_error_t TCPSocket::sendto(const SocketAddress &, const void *data, nsapi_size_t size) {
    return send(data, size);
}
nsapi_size_or_error_t TCPSocket::recvfrom(SocketAddress *address, void *data, nsapi_size_t size) {
    if (address != NULL) {
        *address = _remote_peer;
    }
    return recv(data, size);
}
nsapi_size_or_error_t TCPSocket::sendto_control(const SocketAddress &, const void *data, nsapi_size_t size,
                                                nsapi_msghdr_t *, nsapi_size_t) {
    return send(data, size);
}
nsapi_size_or_error_t TCPSocket::recvfrom_control(SocketAddress *address, void *data, nsapi_size_t size,
                                                  nsapi_msghdr_t *, nsapi_size_t) {
    return recvfrom(address, data, size);
}
nsapi_error_t TCPSocket::bind(const SocketAddress &) {
    return NSAPI_ERROR_UNSUPPORTED;
}
void TCPSocket::set_blocking(bool blocking) {
    set_timeout(blocking ? -1 : 0);
}
void TCPSocket::set_timeout(int timeout) {
    _timeout = (timeout >= 0) ? (uint32_t)timeout : osWaitForever;
}
void TCPSocket::sigio(mbed::Callback<void()> func) {
    _callback = func;
}
nsapi_error_t TCPSocket::setsockopt(int level, int optname, const void *, unsigned) {
    if (_fd < 0) {
        return NSAPI_ERROR_NO_SOCKET;
    }
    g_shim_stats.setsockopt_calls++;
    if (level == NSAPI_SOCKET && (optname == NSAPI_KEEPALIVE || optname == NSAPI_KEEPIDLE ||
                                  optname == NSAPI_KEEPINTVL || optname == NSAPI_REUSEADDR)) {
        return NSAPI_ERROR_OK;
    }
    return NSAPI_ERROR_UNSUPPORTED; // LWIP::setsockopt() has no NSAPI_LINGER case
}
nsapi_error_t TCPSocket::getsockopt(int, int, void *, unsigned *) {
    return NSAPI_ERROR_UNSUPPORTED;
}
Socket *TCPSocket::accept(nsapi_error_t *error) {
    if (error != NULL) {
        *error = NSAPI_ERROR_UNSUPPORTED;
    }
    return NULL;
}
nsapi_error_t TCPSocket::listen(int) {
    return NSAPI_ERROR_UNSUPPORTED;
}
nsapi_error_t TCPSocket::getpeername(SocketAddress *address) {
    if (_fd < 0) {
        return NSAPI_ERROR_NO_SOCKET;
    }
    if (!_remote_peer) {
        return NSAPI_ERROR_NO_CONNECTION;
    }
    *address = _remote_peer;
    return NSAPI_ERROR_OK;
}
