// SPDX-License-Identifier: CC0-1.0
// Knobs and counters of the PC stand-in (see src/shim.cpp).
#pragma once
struct ShimConfig {
    int socket_max;           // MBED_CONF_LWIP_SOCKET_MAX on the Opta
    int other_sockets_in_use; // slots held by something else (a web server)
    int sndbuf;               // 0: no model. 1072: the Opta's TCP_SND_BUF
    int rtt_us;               // model: bytes are acknowledged after this
    int close_wait_ms;        // TCP_CLOSE_TIMEOUT
    int connect_abort_ms;     // SYN resends given up (about 21 s on the Opta)
    int dns_fail;
    int dns_delay_ms;
    int recv_chunk;           // 0: no cap. 536: one LWIP segment per read
    unsigned long millis_offset;
    long blackhole_after_calls; // 0: off. After this many socket calls the link is dead
    long kill_data_after;       // 0: off. Reset the 2nd+ socket after it has sent this many bytes
    int dns_dead_ms;            // a name lookup on a dead link takes this long, then fails
    int kernel_sndbuf;          // 0: the kernel's own. N: SO_SNDBUF of every connection, so that
                                // a peer that stops reading holds the sender up after a few KB
    int recv_cost_us;           // a read that brings bytes takes this long. A PC reads faster than
                                // any server sends; on the Opta a sender can keep the receive
                                // buffers filled for as long as it goes on
    ShimConfig()
        : socket_max(4), other_sockets_in_use(0), sndbuf(0), rtt_us(1000), close_wait_ms(1000),
          connect_abort_ms(21000), dns_fail(0), dns_delay_ms(0), recv_chunk(0), millis_offset(0),
          blackhole_after_calls(0), kill_data_after(0), dns_dead_ms(15000), kernel_sndbuf(0),
          recv_cost_us(0) {}
};
struct ShimStats {
    int opens, closes, sockets_live, sockets_live_max, open_refused, objects_live;
    int connects, fin_sent, dns_queries, setsockopt_calls;
    int model_blocks, model_partial_writes;
    int kernel_full;          // writes the kernel had no room for (the peer does not read)
    unsigned long long bytes_sent, bytes_received, delay_ms;
    long long close_wait_us, connect_us;
    long io_calls;
    int blackholed, killed;
    ShimStats() { __builtin_memset(this, 0, sizeof(*this)); }
};
extern ShimConfig g_shim;
extern ShimStats g_shim_stats;
long long shim_now_us();
