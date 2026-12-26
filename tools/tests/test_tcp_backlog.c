#include <string.h>
#include "kernel_stubs.h"
#include "../../src/net/net.c"

static uint64_t ticks;
static unsigned int frames;
uint64_t scheduler_ticks(void) { return ticks; }
int maios_poll_keyboard_interrupt(void) { return 0; }
void maios_clear_keyboard_interrupt(void) { }
int netsock_input(uint32_t source, uint8_t protocol, const uint8_t *payload, uint16_t length)
{ (void)source; (void)protocol; (void)payload; (void)length; return 0; }
int netsock_tcp_port_taken(uint16_t port) { (void)port; return 0; }
void net_thread_kick(void) { }
void io_event_signal(void) { }
uint32_t io_event_generation(void) { return 0; }
int io_event_wait(uint32_t seen, uint64_t deadline) { (void)seen; (void)deadline; return 0; }
int e1000_receive(uint8_t *frame, uint16_t capacity) { (void)frame; (void)capacity; return 0; }
int e1000_send(const uint8_t *frame, uint16_t length) { (void)frame; (void)length; ++frames; return 1; }

static void packet(ipv4_packet_t *ip,uint8_t data[64],uint16_t port,uint8_t flags,uint32_t seq,uint32_t ack,const char *body)
{
    size_t n=body?strlen(body):0;
    memset(data,0,64);ip->source=0x0a000202;ip->destination=local_ip;ip->protocol=6;ip->length=(uint16_t)(20+n);
    put_be16(data,port);put_be16(data+2,8070);put_be32(data+4,seq);put_be32(data+8,ack);data[12]=0x50;data[13]=flags;put_be16(data+14,4096);
    if(n)memcpy(data+20,body,n);
    put_be16(data+16,tcp_checksum(ip->source,ip->destination,data,ip->length));
}
int main(void)
{
    uint8_t mac[6]={0x52,0x54,0,1,2,3},data[64];ipv4_packet_t ip;
    net_init(mac);arp_learn(0x0a000202,mac);net_tcp_server_begin(8070,0);
    tcp_state.address=0x12345678;tcp_state.connected=1;tcp_state.send_sequence=500;
    packet(&ip,data,50000,0x02,100,0,0);tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[0].phase==1 && frames==1 && tcp_state.address==0x12345678);
    uint32_t ack=tcp_backlog[0].tcp.send_sequence;
    packet(&ip,data,50000,0x10,101,ack,0);tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[0].phase==2);
    packet(&ip,data,50000,0x18,101,ack,"GET /");tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[0].tcp.pending_length==5 && !memcmp(tcp_backlog[0].tcp.pending,"GET /",5));
    packet(&ip,data,50001,0x02,300,0,0);tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[1].phase==1 && tcp_state.send_sequence==500);
    ticks=TCP_SERVER_IDLE_TICKS+1;packet(&ip,data,50002,0x02,500,0,0);tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[0].phase==1 && tcp_backlog[0].tcp.remote_port==50002);
    net_tcp_server_end();assert(!tcp_server_port && !tcp_backlog[0].phase);

    net_tcp_server_begin(8070,0);tcp_state.connected=0;ticks=0;
    packet(&ip,data,50003,0x02,700,0,0);tcp_server_dispatch(&ip,data);
    ack=tcp_backlog[0].tcp.send_sequence;
    packet(&ip,data,50003,0x18,701,ack,"GET /");tcp_server_dispatch(&ip,data);
    assert(net_tcp_accept(8070)==1);
    assert(net_tcp_send((const uint8_t *)"hello",5));
    assert(net_tcp_close() && tcp_backlog[0].phase==3);
    uint32_t base=tcp_backlog[0].tx_base;
    tcp_server_progress();assert(tcp_backlog[0].tx_sent==5);
    packet(&ip,data,50003,0x10,706,base+5,0);tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[0].tx_acked==5);
    tcp_server_progress();assert(tcp_backlog[0].phase==4);
    packet(&ip,data,50003,0x10,706,base+6,0);tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[0].phase==4 && tcp_backlog[0].fin_acked);
    packet(&ip,data,50003,0x11,706,base+6,0);tcp_server_dispatch(&ip,data);
    assert(tcp_backlog[0].phase==0);
    net_tcp_server_end();
    return 0;
}
