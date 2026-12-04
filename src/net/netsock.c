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

#define NS_TCP_COUNT 48u
#define NS_UDP_COUNT 16u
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

enum { TCP_FREE, TCP_SYN_SENT, TCP_OPEN, TCP_DEAD };

typedef struct {
    uint8_t state, app_closed, write_closed, fin_sent, fin_acked, peer_fin, ack_pending;
    int error;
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
    uint32_t peer_ip;
    uint8_t head, count;
    ns_datagram_t queue[NS_UDP_QUEUE];
} ns_udp_t;

extern void maios_linux_console_write(const char *text, size_t length);
static unsigned int claude_traces;
static void claude_trace(const char *what, uint32_t ip, uint16_t port, int value)
{
    if (claude_traces++ > 300) return;
    char line[96]; size_t n = 0;
    const char *prefix = "CLAUDEDBG udp ";
    while (*prefix) line[n++] = *prefix++;
    while (*what) line[n++] = *what++;
    line[n++] = ' ';
    for (int shift = 24; shift >= 0; shift -= 8) {
        unsigned int octet = (ip >> shift) & 255u;
        if (octet >= 100) line[n++] = (char)('0' + octet / 100);
        if (octet >= 10) line[n++] = (char)('0' + octet / 10 % 10);
        line[n++] = (char)('0' + octet % 10);
        line[n++] = shift ? '.' : ':';
    }
    char digits[12]; int d = 0; unsigned int v = port;
    do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (d) line[n++] = digits[--d];
    line[n++] = ' ';
    if (value < 0) { line[n++] = '-'; value = -value; }
    v = (unsigned int)value; d = 0;
    do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (d) line[n++] = digits[--d];
    line[n++] = '\n';
    maios_linux_console_write(line, n);
}

static ns_tcp_t tcp[NS_TCP_COUNT];
static ns_udp_t udp[NS_UDP_COUNT];
static uint16_t next_port = NS_PORT_FIRST;
static uint32_t sequence_seed = 0x6d61694fu;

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

static void restart_timer(ns_tcp_t *c, uint64_t now)
{
    c->timer = now + c->rto;
}

/* Sends whatever the windows allow: data, then FIN, then a bare ACK if one is
 * still owed. */
static void tcp_output(ns_tcp_t *c, uint64_t now)
{
    if (c->state != TCP_OPEN) return;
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
    if (!c->timer || now < c->timer) return;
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
        }
        return;
    }
    if (c->state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) != (TCP_SYN | TCP_ACK) || acknowledgment != c->iss + 1u)
            return;
        c->rcv_nxt = sequence + 1u;
        c->snd_una = c->snd_nxt = c->iss + 1u;
        c->peer_window = window;
        c->mss = NS_MSS;
        for (uint16_t i = 20; i + 1u < offset;) { /* options: take the peer's MSS */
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

static void udp_input(uint32_t source, const uint8_t *datagram, uint16_t length)
{
    if (length < 8) return;
    uint16_t source_port = be16(datagram), destination_port = be16(datagram + 2);
    uint16_t udp_length = be16(datagram + 4);
    if (udp_length < 8 || udp_length > length) return;
    if (be16(datagram + 6) &&
        transport_checksum(source, local_address(), 17, datagram, udp_length) != 0) return;
    for (unsigned int i = 0; i < NS_UDP_COUNT; ++i) {
        ns_udp_t *u = &udp[i];
        if (!u->used || u->local_port != destination_port) continue;
        if (u->connected && (u->peer_ip != source || u->peer_port != source_port)) { claude_trace("drop-peer", source, source_port, destination_port); return; }
        if (u->count == NS_UDP_QUEUE || udp_length - 8u > NS_UDP_PAYLOAD) { claude_trace("drop-full", source, source_port, u->count); return; }
        claude_trace("queued", source, destination_port, udp_length - 8);
        ns_datagram_t *entry = &u->queue[(u->head + u->count) % NS_UDP_QUEUE];
        entry->address = source;
        entry->port = source_port;
        entry->length = (uint16_t)(udp_length - 8u);
        memcpy(entry->data, datagram + 8, entry->length);
        ++u->count;
        return;
    }
    claude_trace("no-socket", source, destination_port, udp_length);
}

int netsock_input(uint32_t source, uint8_t protocol, const uint8_t *payload, uint16_t length)
{
    if (length < 8) return 0;
    uint16_t destination_port = be16(payload + 2);
    if (destination_port < NS_PORT_FIRST || destination_port > NS_PORT_LAST) return 0;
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
        if (c->state != TCP_FREE && c->local_port == destination_port &&
            c->remote_port == source_port && c->remote_ip == source) {
            tcp_input(c, payload, length);
            return 1;
        }
    }
    return 1; /* stray segment for a port we own: drop it */
}

void netsock_service(void)
{
    scheduler_critical_enter();
    for (unsigned int i = 0; i < 4; ++i) net_poll_without_keyboard();
    uint64_t now = scheduler_ticks();
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i) {
        ns_tcp_t *c = &tcp[i];
        if (c->state == TCP_FREE) continue;
        tcp_timeout(c, now);
        /* Reopen the window once the application has drained the buffer. */
        if (c->state == TCP_OPEN && c->advertised < NS_MSS && receive_window(c) >= NS_MSS)
            c->ack_pending = 1;
        tcp_output(c, now);
        tcp_maybe_free(c, now);
    }
    scheduler_critical_leave();
}

int netsock_tcp_connect(uint32_t address, uint16_t port)
{
    scheduler_critical_enter();
    int result = -NS_EMFILE;
    for (unsigned int i = 0; i < NS_TCP_COUNT; ++i) {
        ns_tcp_t *c = &tcp[i];
        if (c->state != TCP_FREE) continue;
        uint16_t local_port = allocate_port();
        if (!local_port) break;
        memset(c, 0, offsetof(ns_tcp_t, tx));
        c->state = TCP_SYN_SENT;
        c->remote_ip = address;
        c->remote_port = port;
        c->local_port = local_port;
        sequence_seed = sequence_seed * 1103515245u + 12345u + (uint32_t)scheduler_ticks();
        c->iss = sequence_seed;
        c->snd_una = c->snd_nxt = c->iss;
        c->mss = NS_MSS;
        c->rto = NS_RTO_INITIAL * 2u;
        send_segment(c, TCP_SYN, c->iss, 0, 0);
        c->snd_nxt = c->iss + 1u;
        restart_timer(c, scheduler_ticks());
        result = (int)i;
        break;
    }
    scheduler_critical_leave();
    return result;
}

int netsock_tcp_state(int handle)
{
    ns_tcp_t *c = tcp_at(handle);
    if (!c || c->state == TCP_DEAD) return NETSOCK_CLOSED;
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
            c->rx_head = (c->rx_head + count) & (NS_BUFFER - 1u);
            c->rx_len -= count;
        }
        result = (int)count;
    } else if (c->peer_fin) result = 0;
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
    else if (c->state == TCP_SYN_SENT) result = -NS_EAGAIN;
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
    if (c) {
        c->write_closed = 1;
        tcp_output(c, scheduler_ticks());
    }
    scheduler_critical_leave();
}

void netsock_tcp_close(int handle)
{
    scheduler_critical_enter();
    ns_tcp_t *c = tcp_at(handle);
    if (c) {
        uint64_t now = scheduler_ticks();
        c->app_closed = 1;
        c->error = 0;
        c->linger = now + NS_LINGER_TICKS;
        if (c->state == TCP_SYN_SENT) c->state = TCP_DEAD;
        else if (c->state == TCP_OPEN && c->rx_len) {
            /* Unread data: abort as Linux does, instead of a graceful FIN. */
            send_reset(c);
            c->state = TCP_DEAD;
        } else {
            c->write_closed = 1;
            tcp_output(c, now);
        }
        tcp_maybe_free(c, now);
    }
    scheduler_critical_leave();
}

uint32_t netsock_tcp_events(int handle)
{
    ns_tcp_t *c = tcp_at(handle);
    if (!c) return 0x018u;
    uint32_t events = 0;
    if (c->rx_len || c->peer_fin) events |= 0x001u;
    if (c->state == TCP_OPEN && !c->write_closed && c->tx_len < NS_BUFFER) events |= 0x004u;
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

void netsock_tcp_endpoints(int handle, uint16_t *local_port, uint32_t *remote_address,
                           uint16_t *remote_port)
{
    ns_tcp_t *c = tcp_at(handle);
    *local_port = c ? c->local_port : 0;
    *remote_address = c ? c->remote_ip : 0;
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
        udp[i].head = udp[i].count = 0;
        result = (int)i;
        break;
    }
    scheduler_critical_leave();
    return result;
}

void netsock_udp_connect(int handle, uint32_t address, uint16_t port)
{
    ns_udp_t *u = udp_at(handle);
    if (!u) return;
    u->connected = address != 0;
    u->peer_ip = address;
    u->peer_port = port;
}

int netsock_udp_send(int handle, uint32_t address, uint16_t port,
                     const uint8_t *data, uint16_t length)
{
    ns_udp_t *u = udp_at(handle);
    if (!u) return -NS_EINVAL;
    if (!address) {
        if (!u->connected) return -NS_ENOTCONN;
        address = u->peer_ip;
        port = u->peer_port;
    }
    if (length > NS_UDP_PAYLOAD) return -NS_EMSGSIZE;
    int ok = net_udp_send(local_address(), address, u->local_port, port, data, length);
    claude_trace(ok ? "sent" : "send-fail", address, u->local_port, length);
    return ok ? (int)length : -NS_ENOMEM;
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

uint16_t netsock_udp_port(int handle)
{
    ns_udp_t *u = udp_at(handle);
    return u ? u->local_port : 0;
}

void netsock_udp_close(int handle)
{
    scheduler_critical_enter();
    ns_udp_t *u = udp_at(handle);
    if (u) u->used = 0;
    scheduler_critical_leave();
}
