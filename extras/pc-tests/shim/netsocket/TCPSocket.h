// SPDX-License-Identifier: CC0-1.0
// PC stand-in for Mbed's TCPSocket over the Opta's LWIP stack. The loops in
// send/recv/connect follow mbed-os 6.17 TCPSocket.cpp; the "stack" calls
// follow LWIPStack.cpp (non-blocking send/recv, blocking connect, close that
// sends FIN and waits up to TCP_CLOSE_TIMEOUT for an answer).
#pragma once
#include "netsocket/Socket.h"
#include "netsocket/NetworkInterface.h"
#include "rtos/EventFlags.h"
#include <deque>
#include <utility>

class TCPSocket : public Socket {
public:
    TCPSocket();
    ~TCPSocket() override;
    nsapi_error_t open(NetworkInterface *net);
    nsapi_error_t close() override;
    nsapi_error_t connect(const SocketAddress &address) override;
    nsapi_size_or_error_t send(const void *data, nsapi_size_t size) override;
    nsapi_size_or_error_t recv(void *data, nsapi_size_t size) override;
    nsapi_size_or_error_t sendto(const SocketAddress &address, const void *data, nsapi_size_t size) override;
    nsapi_size_or_error_t recvfrom(SocketAddress *address, void *data, nsapi_size_t size) override;
    nsapi_size_or_error_t sendto_control(const SocketAddress &address, const void *data, nsapi_size_t size,
                                         nsapi_msghdr_t *control, nsapi_size_t control_size) override;
    nsapi_size_or_error_t recvfrom_control(SocketAddress *address, void *data, nsapi_size_t size,
                                           nsapi_msghdr_t *control, nsapi_size_t control_size) override;
    nsapi_error_t bind(const SocketAddress &address) override;
    void set_blocking(bool blocking) override;
    void set_timeout(int timeout) override;
    void sigio(mbed::Callback<void()> func) override;
    nsapi_error_t setsockopt(int level, int optname, const void *optval, unsigned optlen) override;
    nsapi_error_t getsockopt(int level, int optname, void *optval, unsigned *optlen) override;
    Socket *accept(nsapi_error_t *error = NULL) override;
    nsapi_error_t listen(int backlog = 1) override;
    nsapi_error_t getpeername(SocketAddress *address) override;

    // --- stand-in internals, used by the event pump ---
    int  shim_fd() const { return _fd; }
    void shim_event();                 // InternetSocket::event()
    bool shim_wants_pollin() const;
    bool shim_wants_pollout() const;
    long long shim_model_wake_us();    // time the modelled send buffer is empty again, or -1
    static const uint32_t READ_FLAG = 0x1u;
    static const uint32_t WRITE_FLAG = 0x2u;
private:
    nsapi_size_or_error_t stack_send(const void *data, nsapi_size_t size);
    nsapi_size_or_error_t stack_recv(void *data, nsapi_size_t size);
    void model_expire(long long now_us);
    int _fd;
    bool _open;
    uint32_t _timeout;
    bool _armed;        // the opposite of InternetSocket::_pending
    bool _kernel_full;  // last write met a full kernel buffer
    bool _model_blocked;// last write met a full modelled send buffer
    rtos::EventFlags _event_flag;
    mbed::Callback<void()> _callback;
    SocketAddress _remote_peer;
    std::deque<std::pair<long long, unsigned> > _unacked; // (time written, bytes)
    int _index;              // order of opening since the last time no socket was open
    unsigned long _sent;     // bytes sent on this socket
    unsigned _dead_queued;   // bytes taken after the link died
};
