#ifndef MAIOS_NETSOCK_H
#define MAIOS_NETSOCK_H

#include <stdint.h>

/* Non-blocking TCP and UDP endpoints for Linux programs.
 *
 * The original net.c TCP code serves one synchronous connection at a time,
 * which is enough for the kernel's curl, HTTP server and SSH but not for a
 * browser that keeps many connections open and polls them. Each endpoint here
 * owns its own sequence space and buffers. Incoming segments only update state
 * (netsock_input runs inside the frame receive loop, where sending could
 * re-enter ARP polling); acknowledgements, retransmissions and window updates
 * go out from netsock_service(), which callers run while they wait.
 *
 * Handles are small non-negative integers. Functions returning int give a
 * non-negative value on success and a negative Linux errno on failure. */

#define NETSOCK_DATAGRAM_MAX 1472u

enum { NETSOCK_CONNECTING = 1, NETSOCK_CONNECTED, NETSOCK_CLOSED };

/* Called by net.c for every IPv4 datagram addressed to us. Returns 1 when the
 * datagram belonged to a netsock endpoint. */
int netsock_input(uint32_t source, uint8_t protocol, const uint8_t *payload, uint16_t length);
/* Receives pending frames, then retransmits, acknowledges and flushes data. */
void netsock_service(void);

int netsock_tcp_connect(uint32_t address, uint16_t port);
int netsock_tcp_state(int handle);
/* Returns and clears the pending socket error (0 when none), as SO_ERROR. */
int netsock_tcp_take_error(int handle);
int netsock_tcp_recv(int handle, uint8_t *data, uint32_t capacity, int peek);
int netsock_tcp_send(int handle, const uint8_t *data, uint32_t length);
void netsock_tcp_shutdown_write(int handle);
void netsock_tcp_close(int handle);
/* Poll bits as Linux defines them: POLLIN 1, POLLOUT 4, POLLERR 8, POLLHUP 16. */
uint32_t netsock_tcp_events(int handle);
uint32_t netsock_tcp_available(int handle);
void netsock_tcp_endpoints(int handle, uint16_t *local_port, uint32_t *remote_address,
                           uint16_t *remote_port);

int netsock_udp_open(void);
void netsock_udp_connect(int handle, uint32_t address, uint16_t port);
int netsock_udp_send(int handle, uint32_t address, uint16_t port,
                     const uint8_t *data, uint16_t length);
int netsock_udp_recv(int handle, uint8_t *data, uint32_t capacity, uint32_t *address,
                     uint16_t *port, int peek);
uint32_t netsock_udp_events(int handle);
uint32_t netsock_udp_available(int handle);
uint16_t netsock_udp_port(int handle);
void netsock_udp_close(int handle);

#endif
