#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "net.h"
#include "netsock.h"
#include "scheduler.h"

#define NS_EAGAIN 11
#define NS_ENOMEM 12
#define NS_EINVAL 22
#define NS_EMFILE 24
#define NS_EPIPE 32
#define NS_ENOTCONN 107
#define NS_ECONNRESET 104
#define NS_ETIMEDOUT 110
#define NS_ECONNREFUSED 111
#define NS_EMSGSIZE 90
#define NS_EADDRINUSE 98
#define NS_EADDRNOTAVAIL 99
#define NS_ENETUNREACH 101

#define NS_TCP_COUNT 128u           /* a loopback connection uses two */
#define NS_UDP_COUNT 64u
#define NS_BACKLOG_MAX 64u
#define NS_LOCAL_WRITABLE 4096u     /* free space that makes a loopback peer writable */
#define NS_BUFFER 65536u            /* per-direction TCP buffer, power of two */
#define NS_MSS 1460u
#define NS_UDP_QUEUE 16u
#define NS_UDP_PAYLOAD 1472u
#define NS_PORT_FIRST 40000u        /* net.c uses 49152+ (TCP) and 53000+ (UDP) */
#define NS_PORT_LAST 48999u
#define NS_RTO_INITIAL 50u          /* ticks at 100 Hz */
#define NS_RTO_MAX 800u
#define NS_SYN_RETRIES 6u
#define NS_DATA_RETRIES 10u
#define NS_LINGER_TICKS 2000u       /* free a closed connection after 20 s at most */

#define TCP_FIN 0x01u
#define TCP_SYN 0x02u
#define TCP_RST 0x04u
#define TCP_PSH 0x08u
#define TCP_ACK 0x10u

enum { TCP_FREE, TCP_SYN_SENT, TCP_OPEN, TCP_DEAD, TCP_BOUND, TCP_LISTEN, TCP_SYN_RECEIVED };

typedef struct {
    uint8_t state, app_closed, write_closed, fin_sent, fin_acked, peer_fin, ack_pending;
    uint8_t read_closed;
    uint8_t is_local;           /* paired endpoint: no segments, no timers but the connect */
    uint8_t pending;            /* waiting in the backlog of `listener` */
    int16_t peer;               /* other endpoint of a loopback pair, or -1 */
    int16_t listener;           /* who accepts this connection, or -1 */
    uint32_t backlog, order;
    int error;
    uint32_t local_ip;          /* 0 for an unbound listener */
    uint32_t shown_ip;          /* what the program connected to, when not remote_ip */
    uint32_t remote_ip;
    uint16_t remote_port, local_port, peer_window, mss;
    uint32_t iss, snd_una, snd_nxt, rcv_nxt;
    uint32_t tx_head, tx_len, tx_sent;
    uint32_t rx_head, rx_len, advertised;
    uint64_t timer, linger;
    uint32_t rto;
    uint8_t retries;
    uint8_t tx[NS_BUFFER];
    uint8_t rx[NS_BUFFER];
} ns_tcp_t;

typedef struct {
    uint32_t address;
    uint16_t port, length;
    uint8_t data[NS_UDP_PAYLOAD];
} ns_datagram_t;

typedef struct {
    uint8_t used, connected;
    uint16_t local_port, peer_port;
    uint32_t local_ip;
    uint32_t peer_ip;
    uint8_t head, count;
    ns_datagram_t queue[NS_UDP_QUEUE];
} ns_udp_t;

static ns_tcp_t tcp[NS_TCP_COUNT];
static ns_udp_t udp[NS_UDP_COUNT];
static uint16_t next_port = NS_PORT_FIRST;
static uint32_t sequence_seed = 0x6d61694fu;
static uint32_t accept_order;

static uint16_t be16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

static uint32_t local_address(void)
{
    uint32_t address = 0;
    net_get_config(&address, 0, 0);
    return address;
}

static int is_loopback(uint32_t address) { return address >> 24 == 127u; }
static int is_own_address(uint32_t address)
{
    return is_loopback(address) || address == local_address();
}
static int addresses_overlap(uint32_t a, uint32_t b) { return !a || !b || a == b; }

static uint16_t transport_checksum(uint32_t source, uint32_t destination, uint8_t protocol,
                                   const uint8_t *segment, uint16_t length)
{
    uint32_t sum = (source >> 16) + (source & 0xffffu) + (destination >> 16) +
                   (destination & 0xffffu) + protocol + length;
    for (uint16_t i = 0; i + 1 < length; i += 2) sum += be16(segment + i);
    if (length & 1u) sum += (uint32_t)segment[length - 1] << 8;
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

static int port_in_use(uint16_t port)
{
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i)
        if (tcp[i].state != TCP_FREE && tcp[i].local_port == port) return 1;
    for (unsigned int i = 0; i < NS_UDP_COUNT; ++i)
        if (udp[i].used && udp[i].local_port == port) return 1;
    return 0;
}

static uint16_t allocate_port(void)
{
    for (unsigned int attempt = 0; attempt <= NS_PORT_LAST - NS_PORT_FIRST; ++attempt) {
        uint16_t port = next_port++;
        if (next_port > NS_PORT_LAST) next_port = NS_PORT_FIRST;
        if (!port_in_use(port)) return port;
    }
    return 0;
}

static ns_tcp_t *tcp_at(int handle)
{
    if (handle < 0 || (unsigned int)handle >= NS_TCP_COUNT || tcp[handle].state == TCP_FREE) return 0;
    return &tcp[handle];
}

static void tcp_fail(ns_tcp_t *c, int error);

static ns_tcp_t *tcp_peer(const ns_tcp_t *c) { return c->is_local ? tcp_at(c->peer) : 0; }

/* New endpoint: everything but the buffers starts at zero. */
static ns_tcp_t *tcp_allocate(uint8_t state)
{
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i) {
        ns_tcp_t *c = &tcp[i];
        if (c->state != TCP_FREE) continue;
        memset(c, 0, offsetof(ns_tcp_t, tx));
        c->state = state;
        c->peer = c->listener = -1;
        c->mss = NS_MSS;
        c->rto = NS_RTO_INITIAL;
        return c;
    }
    return 0;
}

static ns_tcp_t *find_listener(uint32_t address, uint16_t port)
{
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i)
        if (tcp[i].state == TCP_LISTEN && tcp[i].local_port == port &&
            addresses_overlap(tcp[i].local_ip, address)) return &tcp[i];
    return 0;
}

static int backlog_full(const ns_tcp_t *listener)
{
    uint32_t count = 0;
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i)
        if (tcp[i].state != TCP_FREE && tcp[i].listener == listener - tcp &&
            (tcp[i].pending || tcp[i].state == TCP_SYN_RECEIVED)) ++count;
    return count >= listener->backlog;
}

static void enter_backlog(ns_tcp_t *c, const ns_tcp_t *listener)
{
    c->listener = (int16_t)(listener - tcp);
    c->pending = 1;
    c->order = ++accept_order;
}

/* Completes a loopback connect when a listener has room. While it does not,
 * the endpoint stays in SYN_SENT and netsock_service() tries again. */
static void local_connect(ns_tcp_t *c)
{
    ns_tcp_t *listener = find_listener(c->remote_ip, c->remote_port);
    if (!listener) { tcp_fail(c, NS_ECONNREFUSED); return; }
    if (backlog_full(listener)) return;
    ns_tcp_t *server = tcp_allocate(TCP_OPEN);
    if (!server) return;
    server->is_local = 1;
    server->local_ip = c->remote_ip;
    server->local_port = c->remote_port;
    server->remote_ip = c->local_ip;
    server->remote_port = c->local_port;
    server->peer = (int16_t)(c - tcp);
    enter_backlog(server, listener);
    c->peer = (int16_t)(server - tcp);
    c->state = TCP_OPEN;
    c->timer = 0;
}

static ns_udp_t *udp_at(int handle)
{
    if (handle < 0 || (unsigned int)handle >= NS_UDP_COUNT || !udp[handle].used) return 0;
    return &udp[handle];
}

static uint32_t receive_window(const ns_tcp_t *c)
{
    uint32_t space = NS_BUFFER - c->rx_len;
    return space > 65535u ? 65535u : space;
}

static void send_segment(ns_tcp_t *c, uint8_t flags, uint32_t sequence,
                         const uint8_t *payload, uint16_t length)
{
    uint8_t segment[24 + NS_MSS];
    uint16_t header = (flags & TCP_SYN) ? 24u : 20u;
    memset(segment, 0, header);
    put16(segment, c->local_port);
    put16(segment + 2, c->remote_port);
    put32(segment + 4, sequence);
    put32(segment + 8, (flags & TCP_ACK) ? c->rcv_nxt : 0);
    segment[12] = (uint8_t)((header / 4u) << 4);
    segment[13] = flags;
    c->advertised = receive_window(c);
    put16(segment + 14, (uint16_t)c->advertised);
    if (flags & TCP_SYN) { segment[20] = 2; segment[21] = 4; put16(segment + 22, NS_MSS); }
    if (length) memcpy(segment + header, payload, length);
    uint16_t total = (uint16_t)(header + length);
    put16(segment + 16, transport_checksum(local_address(), c->remote_ip, 6, segment, total));
    (void)net_ipv4_send(c->remote_ip, 6, segment, total);
    if (flags & TCP_ACK) c->ack_pending = 0;
}

static void send_reset(ns_tcp_t *c)
{
    send_segment(c, TCP_RST | TCP_ACK, c->snd_nxt, 0, 0);
}

static void tcp_fail(ns_tcp_t *c, int error)
{
    if (!c->app_closed && !c->error) c->error = error;
    c->state = TCP_DEAD;
    c->timer = 0;
}

/* Ends a loopback pair: the other side sees EOF, or a reset if data was lost. */
static void local_disconnect(ns_tcp_t *c, int reset)
{
    ns_tcp_t *peer = tcp_peer(c);
    c->peer = -1;
    if (!peer) return;
    peer->peer = -1;
    if (reset) tcp_fail(peer, NS_ECONNRESET);
    else peer->peer_fin = 1;
}

/* The connections nobody accepted die with their listener. */
static void drop_backlog(ns_tcp_t *listener)
{
    int index = (int)(listener - tcp);
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i) {
        ns_tcp_t *c = &tcp[i];
        if (c->state == TCP_FREE || c->listener != index) continue;
        c->listener = -1;
        if (!c->pending && c->state != TCP_SYN_RECEIVED) continue;
        c->pending = 0;
        if (c->is_local) local_disconnect(c, 1);
        else send_reset(c);
        c->app_closed = 1;
        c->state = TCP_DEAD;
        c->timer = 0;
    }
}

static void restart_timer(ns_tcp_t *c, uint64_t now)
{
    c->timer = now + c->rto;
}

/* Sends whatever the windows allow: data, then FIN, then a bare ACK if one is
 * still owed. */
static void tcp_output(ns_tcp_t *c, uint64_t now)
{
    if (c->state == TCP_SYN_RECEIVED && c->ack_pending) {
        send_segment(c, TCP_SYN | TCP_ACK, c->iss, 0, 0);
        if (!c->timer) restart_timer(c, now);
        return;
    }
    if (c->state != TCP_OPEN || c->is_local) return;
    uint32_t window = c->peer_window;
    while (c->tx_sent < c->tx_len && c->tx_sent < window) {
        uint32_t count = c->tx_len - c->tx_sent;
        if (count > window - c->tx_sent) count = window - c->tx_sent;
        if (count > c->mss) count = c->mss;
        uint8_t payload[NS_MSS];
        uint32_t start = (c->tx_head + c->tx_sent) & (NS_BUFFER - 1u);
        for (uint32_t i = 0; i < count; ++i) payload[i] = c->tx[(start + i) & (NS_BUFFER - 1u)];
        uint8_t flags = TCP_ACK;
        if (c->tx_sent + count == c->tx_len) flags |= TCP_PSH;
        send_segment(c, flags, c->snd_una + c->tx_sent, payload, (uint16_t)count);
        c->tx_sent += count;
        c->snd_nxt = c->snd_una + c->tx_sent;
        if (!c->timer) restart_timer(c, now);
    }
    if (c->write_closed && !c->fin_sent && c->tx_sent == c->tx_len) {
        send_segment(c, TCP_FIN | TCP_ACK, c->snd_nxt, 0, 0);
        c->fin_sent = 1;
        c->snd_nxt++;
        if (!c->timer) restart_timer(c, now);
    }
    if (c->ack_pending) send_segment(c, TCP_ACK, c->snd_nxt, 0, 0);
}

static void tcp_timeout(ns_tcp_t *c, uint64_t now)
{
    if (c->is_local && c->state == TCP_SYN_SENT) {
        /* Um backlog cheio há 60 s conta como servidor travado. */
        if (now >= c->timer) tcp_fail(c, NS_ETIMEDOUT);
        else local_connect(c);
        return;
    }
    if (!c->timer || now < c->timer) return;
    if (c->state == TCP_SYN_RECEIVED) {
        if (++c->retries > NS_SYN_RETRIES) { c->app_closed = 1; c->state = TCP_DEAD; return; }
        c->rto = c->rto * 2u > NS_RTO_MAX ? NS_RTO_MAX : c->rto * 2u;
        c->ack_pending = 1;
        restart_timer(c, now);
        return;
    }
    if (c->state == TCP_SYN_SENT) {
        if (++c->retries > NS_SYN_RETRIES) { tcp_fail(c, NS_ETIMEDOUT); return; }
        c->rto = c->rto * 2u > NS_RTO_MAX ? NS_RTO_MAX : c->rto * 2u;
        send_segment(c, TCP_SYN, c->iss, 0, 0);
        restart_timer(c, now);
        return;
    }
    if (c->state != TCP_OPEN) { c->timer = 0; return; }
    if (c->snd_una == c->snd_nxt && c->tx_len == 0) { c->timer = 0; return; }
    if (++c->retries > NS_DATA_RETRIES) {
        send_reset(c);
        tcp_fail(c, NS_ETIMEDOUT);
        return;
    }
    c->rto = c->rto * 2u > NS_RTO_MAX ? NS_RTO_MAX : c->rto * 2u;
    /* Go back to the first unacknowledged byte. */
    c->tx_sent = 0;
    if (c->fin_sent && !c->fin_acked) c->fin_sent = 0;
    c->snd_nxt = c->snd_una;
    c->timer = 0;
    if (c->peer_window == 0 && c->tx_len) {
        /* Zero-window probe: one byte past the closed window. */
        uint8_t byte = c->tx[c->tx_head];
        send_segment(c, TCP_ACK, c->snd_una, &byte, 1);
        c->tx_sent = 1;
        c->snd_nxt = c->snd_una + 1u;
        restart_timer(c, now);
        return;
    }
    tcp_output(c, now);
    if (!c->timer) restart_timer(c, now);
}

static void tcp_maybe_free(ns_tcp_t *c, uint64_t now)
{
    if (!c->app_closed) return;
    int finished = c->state == TCP_DEAD ||
                   (c->fin_acked && (c->peer_fin || now >= c->linger)) ||
                   now >= c->linger + NS_LINGER_TICKS;
    if (!finished) return;
    memset(c, 0, offsetof(ns_tcp_t, tx));
}

static void take_peer_mss(ns_tcp_t *c, const uint8_t *segment, uint8_t offset)
{
    for (uint16_t i = 20; i + 1u < offset;) {
        uint8_t kind = segment[i];
        if (kind == 0) break;
        if (kind == 1) { ++i; continue; }
        uint8_t size = segment[i + 1u];
        if (size < 2 || i + size > offset) break;
        if (kind == 2 && size == 4) {
            uint16_t mss = be16(segment + i + 2u);
            if (mss >= 536u && mss < c->mss) c->mss = mss;
        }
        i = (uint16_t)(i + size);
    }
}

/* SYN for a listener. The SYN-ACK goes out from netsock_service(). */
static void tcp_passive_open(const ns_tcp_t *listener, uint32_t source, const uint8_t *segment,
                             uint8_t offset)
{
    if (backlog_full(listener)) return; /* the peer retransmits its SYN */
    ns_tcp_t *c = tcp_allocate(TCP_SYN_RECEIVED);
    if (!c) return;
    c->listener = (int16_t)(listener - tcp);
    c->local_ip = local_address();
    c->local_port = listener->local_port;
    c->remote_ip = source;
    c->remote_port = be16(segment);
    c->rcv_nxt = be32(segment + 4) + 1u;
    c->peer_window = be16(segment + 14);
    take_peer_mss(c, segment, offset);
    sequence_seed = sequence_seed * 1103515245u + 12345u + (uint32_t)scheduler_ticks();
    c->iss = sequence_seed;
    c->snd_una = c->snd_nxt = c->iss + 1u;
    c->ack_pending = 1;
}

static void tcp_input(ns_tcp_t *c, const uint8_t *segment, uint16_t length)
{
    uint8_t offset = (uint8_t)((segment[12] >> 4) * 4u);
    uint8_t flags = segment[13];
    uint32_t sequence = be32(segment + 4), acknowledgment = be32(segment + 8);
    uint16_t window = be16(segment + 14);
    const uint8_t *payload = segment + offset;
    uint32_t payload_length = length - offset;

    if (flags & TCP_RST) {
        if (c->state == TCP_SYN_SENT) {
            if ((flags & TCP_ACK) && acknowledgment == c->iss + 1u) tcp_fail(c, NS_ECONNREFUSED);
        } else if (c->state == TCP_OPEN && seq_le(c->rcv_nxt, sequence) &&
                   seq_lt(sequence, c->rcv_nxt + NS_BUFFER)) {
            tcp_fail(c, NS_ECONNRESET);
            if (c->pending) { c->pending = 0; c->app_closed = 1; }
        } else if (c->state == TCP_SYN_RECEIVED && sequence == c->rcv_nxt) {
            c->app_closed = 1;
            c->state = TCP_DEAD;
        }
        return;
    }
    if (c->state == TCP_SYN_RECEIVED) {
        if (flags & TCP_SYN) { c->ack_pending = 1; return; } /* our SYN-ACK was lost */
        if (!(flags & TCP_ACK) || acknowledgment != c->snd_nxt) return;
        ns_tcp_t *listener = tcp_at(c->listener);
        if (!listener || listener->state != TCP_LISTEN) return;
        c->state = TCP_OPEN;
        c->timer = 0;
        c->retries = 0;
        c->rto = NS_RTO_INITIAL;
        c->ack_pending = 0;
        enter_backlog(c, listener);
    }
    if (c->state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) != (TCP_SYN | TCP_ACK) || acknowledgment != c->iss + 1u)
            return;
        c->rcv_nxt = sequence + 1u;
        c->snd_una = c->snd_nxt = c->iss + 1u;
        c->peer_window = window;
        take_peer_mss(c, segment, offset);
        c->state = TCP_OPEN;
        c->timer = 0;
        c->retries = 0;
        c->rto = NS_RTO_INITIAL;
        c->ack_pending = 1;
        return;
    }
    if (c->state != TCP_OPEN) return;
    if (flags & TCP_SYN) { c->ack_pending = 1; return; } /* our ACK of SYN-ACK was lost */

    if (flags & TCP_ACK) {
        if (seq_lt(c->snd_una, acknowledgment) && seq_le(acknowledgment, c->snd_nxt)) {
            uint32_t acked = acknowledgment - c->snd_una;
            uint32_t data = acked < c->tx_sent ? acked : c->tx_sent;
            c->tx_head = (c->tx_head + data) & (NS_BUFFER - 1u);
            c->tx_len -= data;
            c->tx_sent -= data;
            if (acked > data && c->fin_sent) c->fin_acked = 1;
            c->snd_una = acknowledgment;
            c->retries = 0;
            c->rto = NS_RTO_INITIAL;
            c->timer = c->snd_una == c->snd_nxt ? 0 : scheduler_ticks() + c->rto;
        }
        if (seq_le(c->snd_una, acknowledgment)) c->peer_window = window;
    }
    if (payload_length || (flags & TCP_FIN)) {
        if (sequence == c->rcv_nxt && !c->peer_fin) {
            uint32_t accepted = payload_length;
            if (!c->app_closed) {
                uint32_t space = NS_BUFFER - c->rx_len;
                if (accepted > space) accepted = space;
                uint32_t tail = (c->rx_head + c->rx_len) & (NS_BUFFER - 1u);
                for (uint32_t i = 0; i < accepted; ++i)
                    c->rx[(tail + i) & (NS_BUFFER - 1u)] = payload[i];
                c->rx_len += accepted;
            }
            c->rcv_nxt += accepted;
            if ((flags & TCP_FIN) && accepted == payload_length) {
                c->rcv_nxt++;
                c->peer_fin = 1;
            }
        }
        c->ack_pending = 1; /* also re-acknowledges duplicates and gaps */
    }
}

/* Queues a datagram on the socket that owns the destination, if any. */
static void udp_deliver(uint32_t source, uint16_t source_port, uint32_t destination,
                        uint16_t destination_port, const uint8_t *data, uint16_t length)
{
    for (unsigned int i = 0; i < NS_UDP_COUNT; ++i) {
        ns_udp_t *u = &udp[i];
        if (!u->used || u->local_port != destination_port ||
            !addresses_overlap(u->local_ip, destination)) continue;
        if (u->connected && (u->peer_ip != source || u->peer_port != source_port)) return;
        if (u->count == NS_UDP_QUEUE || length > NS_UDP_PAYLOAD) return;
        ns_datagram_t *entry = &u->queue[(u->head + u->count) % NS_UDP_QUEUE];
        entry->address = source;
        entry->port = source_port;
        entry->length = length;
        memcpy(entry->data, data, length);
        ++u->count;
        io_event_signal();
        return;
    }
}

static void udp_input(uint32_t source, const uint8_t *datagram, uint16_t length)
{
    if (length < 8) return;
    uint16_t source_port = be16(datagram), destination_port = be16(datagram + 2);
    uint16_t udp_length = be16(datagram + 4);
    if (udp_length < 8 || udp_length > length) return;
    if (be16(datagram + 6) &&
        transport_checksum(source, local_address(), 17, datagram, udp_length) != 0) return;
    udp_deliver(source, source_port, local_address(), destination_port, datagram + 8,
                (uint16_t)(udp_length - 8u));
}

int netsock_input(uint32_t source, uint8_t protocol, const uint8_t *payload, uint16_t length)
{
    if (length < 8) return 0;
    uint16_t destination_port = be16(payload + 2);
    int own_range = destination_port >= NS_PORT_FIRST && destination_port <= NS_PORT_LAST;
    if (!own_range && !port_in_use(destination_port)) return 0;
    if (protocol == 17) {
        udp_input(source, payload, length);
        return 1;
    }
    if (protocol != 6 || length < 20) return 0;
    uint8_t offset = (uint8_t)((payload[12] >> 4) * 4u);
    if (offset < 20 || offset > length) return 1;
    if (transport_checksum(source, local_address(), 6, payload, length) != 0) return 1;
    uint16_t source_port = be16(payload);
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i) {
        ns_tcp_t *c = &tcp[i];
        if (c->state != TCP_FREE && c->state != TCP_BOUND && c->state != TCP_LISTEN &&
            !c->is_local && c->local_port == destination_port && c->remote_port == source_port && c->remote_ip == source) {
            tcp_input(c, payload, length);
            /* Dados, ACK (libera espaço para enviar), FIN ou RST: quem espera
             * em poll/recv/send/connect confere de novo. */
            io_event_signal();
            return 1;
        }
    }
    if ((payload[13] & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN) {
        const ns_tcp_t *listener = find_listener(local_address(), destination_port);
        if (listener) tcp_passive_open(listener, source, payload, offset);
    }
    return 1; /* any other stray segment for a port we own is dropped */
}

void netsock_service(void)
{
    scheduler_critical_enter();
    for (unsigned int i = 0; i < 4; ++i) net_poll_without_keyboard();
    uint64_t now = scheduler_ticks();
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i) {
        ns_tcp_t *c = &tcp[i];
        if (c->state == TCP_FREE || c->state == TCP_BOUND || c->state == TCP_LISTEN) continue;
        uint8_t before = c->state;
        tcp_timeout(c, now);
        if (c->state != before) io_event_signal(); /* desistiu: conexão morta */
        /* Reopen the window once the application has drained the buffer. */
        if (c->state == TCP_OPEN && !c->is_local && c->advertised < NS_MSS && receive_window(c) >= NS_MSS)
            c->ack_pending = 1;
        tcp_output(c, now);
        tcp_maybe_free(c, now);
    }
    scheduler_critical_leave();
}

int netsock_tcp_port_taken(uint16_t port)
{
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i)
        if ((tcp[i].state == TCP_BOUND || tcp[i].state == TCP_LISTEN) && tcp[i].local_port == port)
            return 1;
    return 0;
}

int netsock_tcp_bind(uint32_t address, uint16_t port)
{
    if (address && !is_own_address(address)) return -NS_EADDRNOTAVAIL;
    scheduler_critical_enter();
    int result = 0;
    if (!port) port = allocate_port();
    else if (!net_tcp_listen_port_available(port)) result = -NS_EADDRINUSE;
    /* Conexões aceitas podem continuar usando a porta (como com SO_REUSEADDR). */
    for (unsigned int i = 0; i < NS_TCP_COUNT && !result; ++i)
        if ((tcp[i].state == TCP_BOUND || tcp[i].state == TCP_LISTEN) &&
            tcp[i].local_port == port && addresses_overlap(tcp[i].local_ip, address))
            result = -NS_EADDRINUSE;
    ns_tcp_t *c = !result && port ? tcp_allocate(TCP_BOUND) : 0;
    if (c) {
        c->local_ip = address;
        c->local_port = port;
        result = (int)(c - tcp);
    } else if (!result) result = -NS_EMFILE;
    scheduler_critical_leave();
    return result;
}

int netsock_tcp_listen(int handle, uint32_t backlog)
{
    ns_tcp_t *c = tcp_at(handle);
    if (!c || (c->state != TCP_BOUND && c->state != TCP_LISTEN)) return -NS_EINVAL;
    c->backlog = !backlog ? 1u : backlog > NS_BACKLOG_MAX ? NS_BACKLOG_MAX : backlog;
    c->state = TCP_LISTEN;
    return 0;
}

int netsock_tcp_accept(int handle)
{
    scheduler_critical_enter();
    int result = -NS_EINVAL;
    ns_tcp_t *listener = tcp_at(handle), *oldest = 0;
    if (listener && listener->state == TCP_LISTEN) {
        result = -NS_EAGAIN;
        for (unsigned int i = 0; i < NS_TCP_COUNT; ++i)
            if (tcp[i].state != TCP_FREE && tcp[i].pending && tcp[i].listener == handle &&
                (!oldest || (int32_t)(tcp[i].order - oldest->order) < 0)) oldest = &tcp[i];
        if (oldest) {
            oldest->pending = 0;
            oldest->listener = -1;
            result = (int)(oldest - tcp);
        }
    }
    scheduler_critical_leave();
    return result;
}

int netsock_tcp_connect(int handle, uint32_t address, uint16_t port)
{
    if (!address) address = NETSOCK_LOOPBACK; /* como no Linux */
    scheduler_critical_enter();
    int result = -NS_EMFILE;
    ns_tcp_t *c = tcp_at(handle);
    if (c && c->state != TCP_BOUND) result = -NS_EINVAL;
    else if (c && is_loopback(c->local_ip) && !is_own_address(address)) result = -NS_ENETUNREACH;
    else {
        uint16_t local_port = c ? c->local_port : allocate_port();
        if (!c && local_port) c = tcp_allocate(TCP_SYN_SENT);
        if (c) {
            uint64_t now = scheduler_ticks();
            c->state = TCP_SYN_SENT;
            c->local_port = local_port;
            c->remote_ip = address;
            c->remote_port = port;
            result = (int)(c - tcp);
            int own = is_own_address(address);
            if (!c->local_ip) c->local_ip = is_loopback(address) ? NETSOCK_LOOPBACK : local_address();
            if (own && !find_listener(address, port) && net_tcp_kernel_server(port)) {
                /* Servidor do próprio kernel (Django, webserver): segmentos de
                 * verdade, que o net.c devolve, com o nosso endereço nas duas pontas. */
                c->shown_ip = address;
                c->remote_ip = local_address();
                own = 0;
            }
            if (own) {
                c->is_local = 1;
                c->timer = now + 6000u;
                local_connect(c);
                io_event_signal();
            } else {
                sequence_seed = sequence_seed * 1103515245u + 12345u + (uint32_t)now;
                c->iss = sequence_seed;
                c->snd_una = c->snd_nxt = c->iss;
                c->rto = NS_RTO_INITIAL * 2u;
                send_segment(c, TCP_SYN, c->iss, 0, 0);
                c->snd_nxt = c->iss + 1u;
                restart_timer(c, now);
            }
        }
    }
    scheduler_critical_leave();
    return result;
}

int netsock_tcp_state(int handle)
{
    ns_tcp_t *c = tcp_at(handle);
    if (!c || c->state == TCP_DEAD) return NETSOCK_CLOSED;
    if (c->state == TCP_BOUND) return NETSOCK_BOUND;
    if (c->state == TCP_LISTEN) return NETSOCK_LISTENING;
    return c->state == TCP_SYN_SENT ? NETSOCK_CONNECTING : NETSOCK_CONNECTED;
}

int netsock_tcp_take_error(int handle)
{
    ns_tcp_t *c = tcp_at(handle);
    if (!c) return 0;
    int error = c->error;
    c->error = 0;
    return error;
}

int netsock_tcp_recv(int handle, uint8_t *data, uint32_t capacity, int peek)
{
    scheduler_critical_enter();
    int result;
    ns_tcp_t *c = tcp_at(handle);
    if (!c) result = -NS_ENOTCONN;
    else if (c->rx_len) {
        uint32_t count = capacity < c->rx_len ? capacity : c->rx_len;
        for (uint32_t i = 0; i < count; ++i) data[i] = c->rx[(c->rx_head + i) & (NS_BUFFER - 1u)];
        if (!peek) {
            if (c->is_local && NS_BUFFER - c->rx_len < NS_LOCAL_WRITABLE)
                io_event_signal(); /* quem escreve pode estar esperando espaço */
            c->rx_head = (c->rx_head + count) & (NS_BUFFER - 1u);
            c->rx_len -= count;
        }
        result = (int)count;
    } else if (c->state == TCP_BOUND || c->state == TCP_LISTEN) result = -NS_ENOTCONN;
    else if (c->peer_fin || c->read_closed) result = 0;
    else if (c->state == TCP_DEAD) {
        result = c->error ? -c->error : 0;
        c->error = 0;
    } else if (c->state == TCP_SYN_SENT) result = -NS_EAGAIN;
    else result = -NS_EAGAIN;
    scheduler_critical_leave();
    return result;
}

int netsock_tcp_send(int handle, const uint8_t *data, uint32_t length)
{
    scheduler_critical_enter();
    int result;
    ns_tcp_t *c = tcp_at(handle);
    if (!c) result = -NS_ENOTCONN;
    else if (c->state == TCP_DEAD) {
        result = c->error ? -c->error : -NS_EPIPE;
        c->error = 0;
    } else if (c->write_closed) result = -NS_EPIPE;
    else if (c->state == TCP_BOUND || c->state == TCP_LISTEN) result = -NS_ENOTCONN;
    else if (c->state == TCP_SYN_SENT) result = -NS_EAGAIN;
    else if (c->is_local) {
        ns_tcp_t *peer = tcp_peer(c);
        uint32_t space = peer ? NS_BUFFER - peer->rx_len : 0;
        uint32_t count = length < space ? length : space;
        if (!peer) result = -NS_EPIPE;
        else if (peer->read_closed) result = (int)length; /* descartado, como no Linux */
        else if (!count) result = -NS_EAGAIN;
        else {
            uint32_t tail = (peer->rx_head + peer->rx_len) & (NS_BUFFER - 1u);
            uint32_t first = NS_BUFFER - tail < count ? NS_BUFFER - tail : count;
            memcpy(peer->rx + tail, data, first);
            memcpy(peer->rx, data + first, count - first);
            peer->rx_len += count;
            io_event_signal();
            result = (int)count;
        }
    }
    else {
        uint32_t space = NS_BUFFER - c->tx_len;
        uint32_t count = length < space ? length : space;
        if (!count) result = -NS_EAGAIN;
        else {
            uint32_t tail = (c->tx_head + c->tx_len) & (NS_BUFFER - 1u);
            for (uint32_t i = 0; i < count; ++i) c->tx[(tail + i) & (NS_BUFFER - 1u)] = data[i];
            c->tx_len += count;
            tcp_output(c, scheduler_ticks());
            result = (int)count;
        }
    }
    scheduler_critical_leave();
    return result;
}

void netsock_tcp_shutdown_write(int handle)
{
    scheduler_critical_enter();
    ns_tcp_t *c = tcp_at(handle);
    if (c && c->state != TCP_BOUND && c->state != TCP_LISTEN) {
        c->write_closed = 1;
        ns_tcp_t *peer = tcp_peer(c);
        if (peer) peer->peer_fin = 1;
        tcp_output(c, scheduler_ticks());
        io_event_signal();
    }
    scheduler_critical_leave();
}

void netsock_tcp_shutdown_read(int handle)
{
    scheduler_critical_enter();
    ns_tcp_t *c = tcp_at(handle);
    if (c && c->state == TCP_LISTEN) {
        c->state = TCP_BOUND;
        drop_backlog(c);
    } else if (c && c->state != TCP_BOUND) c->read_closed = 1;
    io_event_signal();
    scheduler_critical_leave();
}

void netsock_tcp_close(int handle)
{
    scheduler_critical_enter();
    ns_tcp_t *c = tcp_at(handle);
    if (c) {
        uint64_t now = scheduler_ticks();
        if (c->state == TCP_LISTEN) drop_backlog(c);
        c->app_closed = 1;
        c->error = 0;
        c->linger = now + NS_LINGER_TICKS;
        if (c->is_local) {
            local_disconnect(c, c->rx_len != 0);
            c->state = TCP_DEAD;
        } else if (c->state != TCP_OPEN) c->state = TCP_DEAD;
        else if (c->rx_len) {
            /* Unread data: abort as Linux does, instead of a graceful FIN. */
            send_reset(c);
            c->state = TCP_DEAD;
        } else {
            c->write_closed = 1;
            tcp_output(c, now);
        }
        tcp_maybe_free(c, now);
        io_event_signal();
    }
    scheduler_critical_leave();
}

uint32_t netsock_tcp_events(int handle)
{
    ns_tcp_t *c = tcp_at(handle);
    if (!c) return 0x018u;
    uint32_t events = 0;
    if (c->state == TCP_BOUND) return 0x014u;
    if (c->state == TCP_LISTEN) {
        for (unsigned int i = 0; i < NS_TCP_COUNT; ++i)
            if (tcp[i].state != TCP_FREE && tcp[i].pending && tcp[i].listener == handle) return 0x001u;
        return 0;
    }
    const ns_tcp_t *peer = tcp_peer(c);
    int writable = !c->is_local ? c->tx_len < NS_BUFFER
                                : !peer || NS_BUFFER - peer->rx_len >= NS_LOCAL_WRITABLE;
    if (c->rx_len || c->peer_fin || c->read_closed) events |= 0x001u;
    if (c->state == TCP_OPEN && !c->write_closed && writable) events |= 0x004u;
    if (c->state == TCP_DEAD) {
        events |= 0x001u | 0x004u | 0x010u;
        if (c->error) events |= 0x008u;
    }
    if (c->peer_fin && c->state == TCP_OPEN && c->write_closed) events |= 0x010u;
    if (c->peer_fin) events |= 0x2000u; /* POLLRDHUP */
    return events;
}

uint32_t netsock_tcp_available(int handle)
{
    ns_tcp_t *c = tcp_at(handle);
    return c ? c->rx_len : 0;
}

void netsock_tcp_endpoints(int handle, uint32_t *local_address_out, uint16_t *local_port,
                           uint32_t *remote_address, uint16_t *remote_port)
{
    ns_tcp_t *c = tcp_at(handle);
    *local_address_out = !c ? 0 : c->shown_ip ? c->shown_ip : c->local_ip;
    *local_port = c ? c->local_port : 0;
    *remote_address = !c ? 0 : c->shown_ip ? c->shown_ip : c->remote_ip;
    *remote_port = c ? c->remote_port : 0;
}

int netsock_udp_open(void)
{
    scheduler_critical_enter();
    int result = -NS_EMFILE;
    for (unsigned int i = 0; i < NS_UDP_COUNT; ++i) {
        if (udp[i].used) continue;
        uint16_t port = allocate_port();
        if (!port) break;
        udp[i].used = 1;
        udp[i].connected = 0;
        udp[i].local_port = port;
        udp[i].local_ip = 0;
        udp[i].head = udp[i].count = 0;
        result = (int)i;
        break;
    }
    scheduler_critical_leave();
    return result;
}

int netsock_udp_bind(int handle, uint32_t address, uint16_t port)
{
    ns_udp_t *u = udp_at(handle);
    if (!u) return -NS_EINVAL;
    if (address && !is_own_address(address)) return -NS_EADDRNOTAVAIL;
    if (port) {
        for (unsigned int i = 0; i < NS_UDP_COUNT; ++i)
            if (&udp[i] != u && udp[i].used && udp[i].local_port == port &&
                addresses_overlap(udp[i].local_ip, address)) return -NS_EADDRINUSE;
        u->local_port = port;
    }
    u->local_ip = address;
    return 0;
}

void netsock_udp_connect(int handle, uint32_t address, uint16_t port)
{
    ns_udp_t *u = udp_at(handle);
    if (!u) return;
    u->connected = port != 0;
    if (u->connected && !address) address = NETSOCK_LOOPBACK;
    u->peer_ip = address;
    u->peer_port = port;
}

int netsock_udp_send(int handle, uint32_t address, uint16_t port,
                     const uint8_t *data, uint16_t length)
{
    ns_udp_t *u = udp_at(handle);
    if (!u) return -NS_EINVAL;
    if (!port) {
        if (!u->connected) return -NS_ENOTCONN;
        address = u->peer_ip;
        port = u->peer_port;
    }
    if (length > NS_UDP_PAYLOAD) return -NS_EMSGSIZE;
    if (!address) address = NETSOCK_LOOPBACK;
    if (is_own_address(address)) {
        uint32_t source = u->local_ip ? u->local_ip : is_loopback(address) ? NETSOCK_LOOPBACK : address;
        scheduler_critical_enter();
        udp_deliver(source, u->local_port, address, port, data, length);
        scheduler_critical_leave();
        return (int)length;
    }
    if (is_loopback(u->local_ip)) return -NS_EINVAL;
    return net_udp_send(local_address(), address, u->local_port, port, data, length)
        ? (int)length : -NS_ENOMEM;
}

int netsock_udp_recv(int handle, uint8_t *data, uint32_t capacity, uint32_t *address,
                     uint16_t *port, int peek)
{
    scheduler_critical_enter();
    int result;
    ns_udp_t *u = udp_at(handle);
    if (!u) result = -NS_EINVAL;
    else if (!u->count) result = -NS_EAGAIN;
    else {
        ns_datagram_t *entry = &u->queue[u->head];
        uint32_t count = entry->length < capacity ? entry->length : capacity;
        memcpy(data, entry->data, count);
        if (address) *address = entry->address;
        if (port) *port = entry->port;
        if (!peek) {
            u->head = (uint8_t)((u->head + 1u) % NS_UDP_QUEUE);
            --u->count;
        }
        result = (int)count; /* the rest of a longer datagram is discarded */
    }
    scheduler_critical_leave();
    return result;
}

uint32_t netsock_udp_events(int handle)
{
    ns_udp_t *u = udp_at(handle);
    if (!u) return 0x018u;
    return (u->count ? 0x001u : 0u) | 0x004u;
}

uint32_t netsock_udp_available(int handle)
{
    ns_udp_t *u = udp_at(handle);
    return u && u->count ? u->queue[u->head].length : 0;
}

void netsock_udp_local(int handle, uint32_t *address, uint16_t *port)
{
    ns_udp_t *u = udp_at(handle);
    *address = !u ? 0 : u->local_ip || !u->connected ? u->local_ip
             : is_loopback(u->peer_ip) ? NETSOCK_LOOPBACK : local_address();
    *port = u ? u->local_port : 0;
}

void netsock_udp_close(int handle)
{
    scheduler_critical_enter();
    ns_udp_t *u = udp_at(handle);
    if (u) u->used = 0;
    scheduler_critical_leave();
}
