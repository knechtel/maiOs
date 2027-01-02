#ifndef MAIOS_NET_H
#define MAIOS_NET_H

#include <stdint.h>

typedef struct {
    uint32_t source;
    uint32_t destination;
    uint16_t length;
    uint8_t protocol;
} ipv4_packet_t;

typedef struct {
    uint32_t source;
    uint16_t source_port;
    uint16_t destination_port;
    uint16_t length;
} udp_packet_t;

void net_init(const uint8_t mac[6]);
void net_poll(void);
void net_poll_without_keyboard(void);
int net_interrupt_pending(void);
/* Gives the TCP client and DNS to `task` (0 frees them); net_client_busy()
 * tells another task that they are taken. */
void net_client_reserve(unsigned int task);
int net_client_busy(void);
void net_clear_interrupt(void);
void net_request_interrupt(void);
int net_background_http_port_available(uint16_t port);
void net_background_http_begin(void);
void net_background_http_end(void);
void net_background_http_interrupt(void);
void net_background_ssh_reset(uint16_t port);
void net_background_ssh_interrupt(void);
int net_tcp_listen_port_available(uint16_t port);
/* A kernel server (webserver, Django) listens on this port. */
int net_tcp_kernel_server(uint16_t port);
int net_ping(uint32_t destination);
int net_dhcp_configure(void);
int net_dns_resolve(const char *name, uint32_t *address);
int net_ipv4_send(uint32_t destination, uint8_t protocol,
                  const uint8_t *payload, uint16_t length);
int net_udp_send(uint32_t source, uint32_t destination,
                 uint16_t source_port, uint16_t destination_port,
                 const uint8_t *payload, uint16_t length);
int net_ipv4_receive(ipv4_packet_t *packet, uint8_t *payload, uint16_t capacity);
int net_udp_receive(udp_packet_t *packet, uint8_t *payload, uint16_t capacity);
void net_get_config(uint32_t *address, uint32_t *mask, uint32_t *gateway);
uint32_t net_get_dns(void);
int net_tcp_connect(uint32_t destination, uint16_t port);
typedef int (*net_tcp_server_request_ready_fn)(const uint8_t *data, uint16_t length);
void net_tcp_server_begin(uint16_t port, net_tcp_server_request_ready_fn ready);
/* Accept each TCP connection as a bidirectional byte stream instead of
   buffering a complete request and response (the HTTP server mode). */
void net_tcp_stream_server_begin(uint16_t port);
int net_tcp_server_busy(void);
void net_tcp_server_end(void);
int net_tcp_accept(uint16_t port);
int net_tcp_send(const uint8_t *data, uint16_t length);
int net_tcp_receive(uint8_t *data, uint16_t capacity, uint16_t *length);
int net_tcp_receive_ready(void);
int net_tcp_receive_nowait(uint8_t *data, uint16_t capacity, uint16_t *length);
int net_tcp_close(void);
void net_tcp_peer(uint32_t *address, uint16_t *port);
enum {
    NET_TCP_SEND_ERROR_NONE = 0,
    NET_TCP_SEND_ERROR_FRAME,
    NET_TCP_SEND_ERROR_RESET,
    NET_TCP_SEND_ERROR_FIN,
    NET_TCP_SEND_ERROR_ACK_TIMEOUT,
    NET_TCP_SEND_ERROR_BAD_ACK_DATA
};
int net_tcp_last_send_error(void);
enum {
    NET_TCP_CONNECT_ERROR_NONE = 0,
    NET_TCP_CONNECT_ERROR_FRAME,
    NET_TCP_CONNECT_ERROR_RESET,
    NET_TCP_CONNECT_ERROR_TIMEOUT
};
int net_tcp_last_connect_error(void);
enum {
    NET_TCP_READ_ERROR_NONE = 0,
    NET_TCP_READ_ERROR_TIMEOUT,
    NET_TCP_READ_ERROR_RESET,
    NET_TCP_READ_ERROR_FIN,
    NET_TCP_READ_ERROR_BAD_SEQUENCE,
    NET_TCP_READ_ERROR_OVERSIZE
};
int net_tcp_last_read_error(void);
typedef int (*net_https_sink_fn)(const uint8_t *data, uint16_t length, void *context);
enum {
    NET_HTTPS_ERROR_NONE = 0,
    NET_HTTPS_ERROR_DNS,
    NET_HTTPS_ERROR_TCP,
    NET_HTTPS_ERROR_CLOCK,
    NET_HTTPS_ERROR_RANDOM,
    NET_HTTPS_ERROR_TLS,
    NET_HTTPS_ERROR_HTTP
};
int net_https_last_error(void);
int net_https_last_tls_error(void);
int net_https_last_io_direction(void);
int net_https_last_tcp_read_error(void);
int net_https_request(const char *host, const char *path, const char *method,
                      const char *headers, const uint8_t *body, uint32_t body_length,
                      net_https_sink_fn sink, void *context,
                      uint32_t *response_length, uint16_t *status_code);
int net_https_get(const char *host, const char *path, uint8_t *response,
                  uint16_t capacity, uint16_t *response_length);

#endif
