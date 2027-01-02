#include "net.h"
#include "netsock.h"
#include "netthread.h"
#include "scheduler.h"

extern int maios_poll_keyboard_interrupt(void);
extern void maios_clear_keyboard_interrupt(void);
extern int maios_background_ssh_context(void);
extern int linux_signal_interrupted(void);
/* A background Django worker owns a separate listener and packet queue. */
static unsigned int background_http_task;
static volatile int primary_interrupt, background_http_interrupt, background_ssh_interrupt;

static int is_background_http_task(void)
{
    return background_http_task && task_current_id() == background_http_task;
}

static volatile int *net_interrupt_flag(void)
{
    if (maios_background_ssh_context()) return &background_ssh_interrupt;
    return is_background_http_task() ? &background_http_interrupt : &primary_interrupt;
}
#define interrupt_pending (*net_interrupt_flag())

void net_background_ssh_interrupt(void)
{
    background_ssh_interrupt = 1;
}

void net_background_http_begin(void)
{
    background_http_interrupt = 0;
    background_http_task = task_current_id();
}

void net_background_http_end(void)
{
    background_http_task = 0;
}

void net_background_http_interrupt(void)
{
    background_http_interrupt = 1;
}

int net_interrupt_pending(void) { return interrupt_pending; }
void net_clear_interrupt(void)
{
    interrupt_pending=0;
    if (!maios_background_ssh_context()) maios_clear_keyboard_interrupt();
}
void net_request_interrupt(void) { interrupt_pending=1; }
#include "e1000.h"

#define ETH_FRAME_MAX 1518u
#define IPV4_HEADER_MIN 20u
#define IPV4_PAYLOAD_MAX (1500u - IPV4_HEADER_MIN)
#define TCP_MSS 1460u
#define ARP_CACHE_SIZE 8u
#define IPV4_QUEUE_SIZE 8u
#define TCP_SERVER_REQUEST_MAX (2048u + 16384u)
#define TCP_SERVER_RESPONSE_MAX (512u * 1024u + 4096u)
#define TCP_SERVER_SEND_WINDOW 4096u
#define TCP_SERVER_RETRY_TICKS 100u
#define ETH_TYPE_ARP 0x0806u
#define ETH_TYPE_IPV4 0x0800u

typedef struct {
    uint32_t ip;
    uint8_t mac[6];
    uint8_t valid;
} arp_entry_t;

typedef struct {
    uint32_t source;
    uint32_t destination;
    uint16_t length;
    uint8_t protocol;
    uint8_t data[IPV4_PAYLOAD_MAX];
} ipv4_queue_entry_t;

static uint8_t local_mac[6];
static uint32_t local_ip = 0x0A00020Fu; /* QEMU user networking: 10.0.2.15 */
static uint32_t subnet_mask = 0xFFFFFF00u;
static uint32_t gateway_ip = 0x0A000202u; /* 10.0.2.2 */
static uint32_t dns_ip = 0x0A000203u; /* 10.0.2.3 */
static arp_entry_t arp_cache[ARP_CACHE_SIZE];
static uint8_t arp_replace;
static uint16_t ipv4_id;
typedef struct {
    ipv4_queue_entry_t entries[IPV4_QUEUE_SIZE];
    uint8_t head, tail, count;
} ipv4_queue_t;
static ipv4_queue_t primary_queue, background_http_queue, background_ssh_queue;
static uint16_t icmp_sequence;
static uint16_t dns_id, udp_port_seed;
typedef struct {
    uint32_t address;
    uint32_t send_sequence;
    uint32_t receive_sequence;
    uint16_t local_port;
    uint16_t remote_port;
    uint16_t pending_length;
    uint8_t connected;
    uint8_t pending_fin;
    uint8_t pending[TCP_SERVER_REQUEST_MAX];
} tcp_state_t;
#define TCP_SERVER_BACKLOG 8u
#define TCP_SERVER_IDLE_TICKS 3000u
typedef struct {
    tcp_state_t tcp;
    uint64_t last_activity;
    uint64_t sent_at;
    uint32_t tx_length,tx_sent,tx_acked,tx_base;
    uint16_t peer_window;
    uint8_t phase; /* 0 free, 1 SYN, 2 receiving, 3 sending, 4 FIN, 5 active */
    uint8_t retries;
    uint8_t fin_acked, peer_fin;
    uint8_t response[TCP_SERVER_RESPONSE_MAX];
} tcp_backlog_entry_t;
typedef struct {
    tcp_state_t connection;
    tcp_backlog_entry_t backlog[TCP_SERVER_BACKLOG];
    uint16_t port;
    int active;
    net_tcp_server_request_ready_fn ready;
    int stream_mode;
    int send_error, connect_error, read_error;
} tcp_context_t;

static tcp_context_t primary_tcp = {.active = -1};
static tcp_context_t background_http_tcp = {.active = -1};
static tcp_context_t background_ssh_tcp;
static uint16_t background_ssh_route_port;

int net_tcp_listen_port_available(uint16_t port)
{
    return primary_tcp.port != port && background_http_tcp.port != port &&
           !netsock_tcp_port_taken(port) &&
           (maios_background_ssh_context() || background_ssh_route_port != port);
}

int net_tcp_kernel_server(uint16_t port)
{
    return port && (primary_tcp.port == port || background_http_tcp.port == port);
}

void net_background_ssh_reset(uint16_t port)
{
    /* Dropbear closes the listening socket before serving a client. Keep
       routing that connection's packets to its worker until the ELF exits. */
    scheduler_critical_enter();
    background_ssh_route_port = port;
    background_ssh_interrupt = 0;
    background_ssh_queue.head = background_ssh_queue.tail = background_ssh_queue.count = 0;
    background_ssh_tcp.connection.connected = 0;
    background_ssh_tcp.active = -1;
    scheduler_critical_leave();
}
int net_background_http_port_available(uint16_t port)
{
    return net_tcp_listen_port_available(port);
}

static uint16_t tcp_port_seed=49152;
static uint32_t tcp_sequence_seed=0x4D41494Fu;

static tcp_context_t *tcp_context(void)
{
    if (maios_background_ssh_context()) return &background_ssh_tcp;
    return is_background_http_task() ? &background_http_tcp : &primary_tcp;
}

#define tcp_state (tcp_context()->connection)
#define tcp_backlog (tcp_context()->backlog)
#define tcp_server_port (tcp_context()->port)
#define tcp_server_active (tcp_context()->active)
#define tcp_server_ready (tcp_context()->ready)
#define tcp_server_stream_mode (tcp_context()->stream_mode)
#define tcp_send_error (tcp_context()->send_error)
#define tcp_connect_error (tcp_context()->connect_error)
#define tcp_read_error (tcp_context()->read_error)

int net_tcp_last_send_error(void){return tcp_send_error;}
int net_tcp_last_connect_error(void){return tcp_connect_error;}
int net_tcp_last_read_error(void){return tcp_read_error;}

static uint16_t be16(const uint8_t *p) { return (uint16_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3]; }
static void put_be16(uint8_t *p,uint16_t n) { p[0]=n>>8;p[1]=n; }
static void put_be32(uint8_t *p,uint32_t n) { p[0]=n>>24;p[1]=n>>16;p[2]=n>>8;p[3]=n; }
static void bytes_copy(uint8_t *d,const uint8_t *s,uint16_t n) { for(uint16_t i=0;i<n;i++)d[i]=s[i]; }

static uint16_t checksum(const uint8_t *data,uint16_t length)
{
    uint32_t sum=0;
    for(uint16_t i=0;i+1<length;i+=2)sum+=be16(data+i);
    if(length&1)sum+=(uint16_t)data[length-1]<<8;
    while(sum>>16)sum=(sum&0xffff)+(sum>>16);
    return (uint16_t)~sum;
}

static uint16_t udp_checksum(uint32_t source,uint32_t destination,const uint8_t *udp,uint16_t length)
{
    uint32_t sum=0;
    uint8_t pseudo[12];
    put_be32(pseudo,source);put_be32(pseudo+4,destination);
    pseudo[8]=0;pseudo[9]=17;put_be16(pseudo+10,length);
    for(uint8_t i=0;i<12;i+=2)sum+=be16(pseudo+i);
    for(uint16_t i=0;i+1<length;i+=2)sum+=be16(udp+i);
    if(length&1)sum+=(uint16_t)udp[length-1]<<8;
    while(sum>>16)sum=(sum&0xffff)+(sum>>16);
    return (uint16_t)~sum;
}

static int send_ethernet(const uint8_t destination[6],uint16_t type,const uint8_t *data,uint16_t length)
{
    uint8_t frame[ETH_FRAME_MAX];
    if(length>ETH_FRAME_MAX-14)return 0;
    bytes_copy(frame,destination,6);bytes_copy(frame+6,local_mac,6);put_be16(frame+12,type);
    bytes_copy(frame+14,data,length);
    scheduler_critical_enter();
    int sent = e1000_send(frame,(uint16_t)(length+14))==1;
    scheduler_critical_leave();
    return sent;
}

static void arp_learn(uint32_t ip,const uint8_t mac[6])
{
    if(!ip||ip==0xFFFFFFFFu||mac[0]&1)return;
    for(uint8_t i=0;i<ARP_CACHE_SIZE;i++)if(arp_cache[i].valid&&arp_cache[i].ip==ip){bytes_copy(arp_cache[i].mac,mac,6);return;}
    arp_entry_t *entry=&arp_cache[arp_replace++%ARP_CACHE_SIZE];entry->ip=ip;bytes_copy(entry->mac,mac,6);entry->valid=1;
}

static int arp_lookup(uint32_t ip,uint8_t mac[6])
{
    for(uint8_t i=0;i<ARP_CACHE_SIZE;i++)if(arp_cache[i].valid&&arp_cache[i].ip==ip){bytes_copy(mac,arp_cache[i].mac,6);return 1;}
    return 0;
}

static int arp_request(uint32_t target_ip)
{
    static const uint8_t broadcast[6]={0xff,0xff,0xff,0xff,0xff,0xff};
    uint8_t arp[28]={0};
    put_be16(arp,1);put_be16(arp+2,ETH_TYPE_IPV4);arp[4]=6;arp[5]=4;put_be16(arp+6,1);
    bytes_copy(arp+8,local_mac,6);put_be32(arp+14,local_ip);put_be32(arp+24,target_ip);
    return send_ethernet(broadcast,ETH_TYPE_ARP,arp,sizeof(arp));
}

static int arp_resolve(uint32_t ip,uint8_t mac[6])
{
    if(ip==local_ip){bytes_copy(mac,local_mac,6);return 1;}
    if(arp_lookup(ip,mac))return 1;
    for(uint8_t attempt=0;attempt<3;attempt++){
        if(!arp_request(ip))return 0;
        for(uint32_t wait=0;wait<1000000;wait++){
            net_poll();
            if(arp_lookup(ip,mac))return 1;
        }
    }
    return 0;
}

static void handle_arp(const uint8_t *frame,uint16_t length)
{
    if(length<42)return;
    const uint8_t *arp=frame+14;
    if(be16(arp)!=1||be16(arp+2)!=ETH_TYPE_IPV4||arp[4]!=6||arp[5]!=4)return;
    uint16_t operation=be16(arp+6);
    if(operation!=1&&operation!=2)return;
    uint32_t sender_ip=be32(arp+14),target_ip=be32(arp+24);
    const uint8_t *sender_mac=arp+8;
    arp_learn(sender_ip,sender_mac);
    if(operation==1&&target_ip==local_ip){
        uint8_t reply[28]={0};
        put_be16(reply,1);put_be16(reply+2,ETH_TYPE_IPV4);reply[4]=6;reply[5]=4;put_be16(reply+6,2);
        bytes_copy(reply+8,local_mac,6);put_be32(reply+14,local_ip);
        bytes_copy(reply+18,sender_mac,6);put_be32(reply+24,sender_ip);
        (void)send_ethernet(sender_mac,ETH_TYPE_ARP,reply,sizeof(reply));
    }
}

/* Entrega um datagrama a quem o espera; 0 se a fila de destino está cheia. */
static int deliver_ipv4(uint32_t source,uint32_t destination,uint8_t protocol,const uint8_t *payload,uint16_t length)
{
    /* Linux program sockets (netsock) consume their own ports directly. */
    if(netsock_input(source,protocol,payload,length))return 1;
    ipv4_queue_t *queue = &primary_queue;
    if (protocol == 6 && length >= 4) {
        uint16_t port = be16(payload + 2);
        if (port && port == background_ssh_route_port) queue = &background_ssh_queue;
        else if (port && port == background_http_tcp.port) queue = &background_http_queue;
    }
    if(length>IPV4_PAYLOAD_MAX||queue->count==IPV4_QUEUE_SIZE)return 0;
    ipv4_queue_entry_t *entry=&queue->entries[queue->tail];
    entry->source=source;entry->destination=destination;entry->protocol=protocol;entry->length=length;
    bytes_copy(entry->data,payload,length);
    queue->tail=(uint8_t)((queue->tail+1)%IPV4_QUEUE_SIZE);queue->count++;
    if(queue!=&primary_queue)io_event_signal();
    return 1;
}

static void handle_ipv4(const uint8_t *frame,uint16_t length)
{
    if(length<14+IPV4_HEADER_MIN)return;
    const uint8_t *ip=frame+14;uint16_t available=length-14;
    uint8_t version=ip[0]>>4,ihl=(ip[0]&0x0f)*4;
    if(version!=4||ihl<IPV4_HEADER_MIN||ihl>60||available<ihl)return;
    uint16_t total=be16(ip+2);
    if(total<ihl||total>available||checksum(ip,ihl)!=0)return;
    uint16_t fragment=be16(ip+6);
    if(fragment&0xbfffu)return; /* Fragment reassembly is not implemented. */
    uint32_t destination=be32(ip+16);
    int dhcp_unicast=ip[9]==17&&total>=ihl+8&&be16(ip+ihl+2)==68;
    if(destination!=local_ip&&destination!=0xFFFFFFFFu&&destination!=(local_ip|~subnet_mask)&&!dhcp_unicast)return;
    (void)deliver_ipv4(be32(ip+12),destination,ip[9],ip+ihl,total-ihl);
}

/* Pacotes que enviamos ao nosso próprio endereço: a placa não os devolveria.
 * Só são entregues no próximo net_poll, porque quem envia pode estar no meio
 * do tratamento de outro pacote. */
#define LOOP_QUEUE_SIZE 64u
static ipv4_queue_entry_t loop_queue[LOOP_QUEUE_SIZE];
static uint8_t loop_head, loop_count;

static int loop_send(uint32_t source,uint8_t protocol,const uint8_t *payload,uint16_t length)
{
    scheduler_critical_enter();
    if(loop_count<LOOP_QUEUE_SIZE){
        ipv4_queue_entry_t *entry=&loop_queue[(loop_head+loop_count++)%LOOP_QUEUE_SIZE];
        entry->source=source;entry->destination=local_ip;entry->protocol=protocol;entry->length=length;
        bytes_copy(entry->data,payload,length);
    } /* cheia: perdido, como na rede; o TCP retransmite */
    net_thread_kick();
    scheduler_critical_leave();
    return 1;
}

static void loop_deliver(void)
{
    for(uint8_t left=loop_count;left;--left){
        const ipv4_queue_entry_t *entry=&loop_queue[loop_head];
        /* Fila do servidor cheia: espera ele esvaziar em vez de perder o pacote. */
        if(!deliver_ipv4(entry->source,entry->destination,entry->protocol,entry->data,entry->length)&&
           entry->length>=4&&net_tcp_kernel_server(be16(entry->data+2)))return;
        loop_head=(uint8_t)((loop_head+1u)%LOOP_QUEUE_SIZE);loop_count--;
    }
}

void net_init(const uint8_t mac[6])
{
    bytes_copy(local_mac,mac,6);
    for(uint8_t i=0;i<ARP_CACHE_SIZE;i++)arp_cache[i].valid=0;
    primary_queue.head=primary_queue.tail=primary_queue.count=arp_replace=0;ipv4_id=0;icmp_sequence=0;
    dns_id=0;udp_port_seed=53000;tcp_port_seed=49152;tcp_sequence_seed=0x4D41494Fu;
    tcp_state.connected=0;
    tcp_server_port=0;
    for(unsigned int i=0;i<TCP_SERVER_BACKLOG;i++)tcp_backlog[i].phase=0;
    local_ip=0x0A00020F;subnet_mask=0xFFFFFF00;gateway_ip=0x0A000202;dns_ip=0x0A000203;
}

static void net_poll_frames(int poll_keyboard)
{
    /* Network waits can call net_poll millions of times per second. Sampling
       the keyboard every 32 polls keeps Ctrl+C responsive without adding a
       port-I/O operation to every network iteration. */
    scheduler_critical_enter();
    static uint8_t keyboard_poll_divider;
    if (poll_keyboard && !interrupt_pending && ++keyboard_poll_divider == 32) {
        keyboard_poll_divider = 0;
        if (maios_poll_keyboard_interrupt()) interrupt_pending = 1;
    }
    if(loop_count)loop_deliver();
    uint8_t frame[ETH_FRAME_MAX];
    for(uint8_t i=0;i<64;i++){
        int length=e1000_receive(frame,sizeof(frame));
        if(length==0)break;
        if(length<0)continue;
        uint16_t type=be16(frame+12);
        if(type==ETH_TYPE_ARP)handle_arp(frame,(uint16_t)length);
        else if(type==ETH_TYPE_IPV4)handle_ipv4(frame,(uint16_t)length);
    }
    scheduler_critical_leave();
}

void net_poll(void)
{
    net_poll_frames(!maios_background_ssh_context());
}

/* Uma espera do SSH: dorme até chegar um pacote ou passar um tick. Ele espera
   dentro de uma syscall, em seção crítica; girando, seguraria o kernel lock.
   Devolve 1 se um sinal interrompeu. */
static int ssh_wait(uint32_t seen)
{
    if(!maios_background_ssh_context())return 0;
    if(linux_signal_interrupted())return 1;
    if(!background_ssh_queue.count)io_event_wait(seen,scheduler_ticks()+1u);
    return 0;
}

void net_poll_without_keyboard(void)
{
    net_poll_frames(0);
}

static int ipv4_send_from(uint32_t source,uint32_t destination,uint8_t protocol,const uint8_t *payload,uint16_t length)
{
    if((length&&!payload)||length>IPV4_PAYLOAD_MAX)return 0;
    if(destination==local_ip&&source==local_ip)return loop_send(source,protocol,payload,length);
    uint8_t target_mac[6];
    if(destination==0xFFFFFFFFu||destination==(local_ip|~subnet_mask)){
        for(uint8_t i=0;i<6;i++)target_mac[i]=0xFF;
    } else {
        uint32_t next_hop=((destination&subnet_mask)==(local_ip&subnet_mask))?destination:gateway_ip;
        if(!arp_resolve(next_hop,target_mac))return 0;
    }
    uint8_t packet[IPV4_HEADER_MIN+IPV4_PAYLOAD_MAX]={0};
    packet[0]=0x45;put_be16(packet+2,IPV4_HEADER_MIN+length);put_be16(packet+4,++ipv4_id);
    put_be16(packet+6,0x4000);packet[8]=64;packet[9]=protocol;
    put_be32(packet+12,source);put_be32(packet+16,destination);
    put_be16(packet+10,checksum(packet,IPV4_HEADER_MIN));
    if(length)bytes_copy(packet+IPV4_HEADER_MIN,payload,length);
    return send_ethernet(target_mac,ETH_TYPE_IPV4,packet,IPV4_HEADER_MIN+length);
}

int net_ipv4_send(uint32_t destination,uint8_t protocol,const uint8_t *payload,uint16_t length)
{
    return ipv4_send_from(local_ip,destination,protocol,payload,length);
}

int net_udp_send(uint32_t source,uint32_t destination,uint16_t source_port,uint16_t destination_port,const uint8_t *payload,uint16_t length)
{
    uint8_t datagram[1480];
    if(length>sizeof(datagram)-8||(length&&!payload))return 0;
    put_be16(datagram,source_port);put_be16(datagram+2,destination_port);
    put_be16(datagram+4,length+8);put_be16(datagram+6,0);
    if(length)bytes_copy(datagram+8,payload,length);
    if(source){uint16_t sum=udp_checksum(source,destination,datagram,length+8);put_be16(datagram+6,sum?sum:0xFFFF);}
    return ipv4_send_from(source,destination,17,datagram,length+8);
}

int net_ipv4_receive(ipv4_packet_t *packet,uint8_t *payload,uint16_t capacity)
{
    if (!packet || !payload) return 0;
    ipv4_queue_t *queue = &primary_queue;
    if (maios_background_ssh_context()) queue = &background_ssh_queue;
    else if (is_background_http_task()) queue = &background_http_queue;
    scheduler_critical_enter();
    int result = 0;
    if (queue->count) {
        ipv4_queue_entry_t *entry = &queue->entries[queue->head];
        result = -1;
        if (entry->length <= capacity) {
            packet->source=entry->source;packet->destination=entry->destination;packet->protocol=entry->protocol;packet->length=entry->length;
            bytes_copy(payload,entry->data,entry->length);
            queue->head=(uint8_t)((queue->head+1)%IPV4_QUEUE_SIZE);queue->count--;
            result = 1;
        }
    }
    scheduler_critical_leave();
    return result;
}

int net_udp_receive(udp_packet_t *packet,uint8_t *payload,uint16_t capacity)
{
    uint8_t data[IPV4_PAYLOAD_MAX];ipv4_packet_t ip;
    if(!packet||!payload)return -1;
    while(net_ipv4_receive(&ip,data,sizeof(data))==1){
        if(ip.protocol!=17||ip.length<8)continue;
        uint16_t length=be16(data+4),checksum_value=be16(data+6);
        if(length<8||length>ip.length)continue;
        if(checksum_value&&udp_checksum(ip.source,ip.destination,data,length)!=0)continue;
        uint16_t payload_length=length-8;
        if(payload_length>capacity)return -1;
        packet->source=ip.source;packet->source_port=be16(data);packet->destination_port=be16(data+2);packet->length=payload_length;
        if(payload_length)bytes_copy(payload,data+8,payload_length);
        return 1;
    }
    return 0;
}

int net_ping(uint32_t destination)
{
    uint8_t request[40]={0};
    static uint8_t reply[IPV4_PAYLOAD_MAX];
    ipv4_packet_t packet;
    uint16_t sequence=++icmp_sequence;
    request[0]=8; /* ICMP Echo Request */
    put_be16(request+4,0x4D41);put_be16(request+6,sequence);
    for(uint8_t i=8;i<sizeof(request);i++)request[i]=(uint8_t)(i^sequence);
    put_be16(request+2,checksum(request,sizeof(request)));
    if(!net_ipv4_send(destination,1,request,sizeof(request)))return -1;

    for(uint32_t wait=0;wait<10000000;wait++){
        net_poll();
        while(net_ipv4_receive(&packet,reply,sizeof(reply))==1){
            if(packet.source!=destination||packet.protocol!=1||packet.length!=sizeof(request))continue;
            if(checksum(reply,packet.length)!=0||reply[0]!=0||reply[1]!=0)continue;
            if(be16(reply+4)!=0x4D41||be16(reply+6)!=sequence)continue;
            return 1;
        }
    }
    return 0;
}

#define DHCP_PORT_CLIENT 68u
#define DHCP_PORT_SERVER 67u
#define DHCP_OPTIONS_OFFSET 240u
#define DHCP_BUFFER_SIZE 576u

static int bytes_equal(const uint8_t *a,const uint8_t *b,uint8_t length)
{
    uint8_t diff=0;
    for(uint8_t i=0;i<length;i++)diff|=a[i]^b[i];
    return diff==0;
}

static int dhcp_option(const uint8_t *message,uint16_t length,uint8_t wanted,uint8_t *value,uint8_t *value_length)
{
    if(length<DHCP_OPTIONS_OFFSET||be32(message+236)!=0x63825363u)return 0;
    uint16_t offset=DHCP_OPTIONS_OFFSET;
    while(offset<length){
        uint8_t code=message[offset++];
        if(code==255)break;
        if(code==0)continue;
        if(offset>=length)return 0;
        uint8_t size=message[offset++];
        if((uint32_t)offset+size>length)return 0;
        if(code==wanted){
            if(size>*value_length)return 0;
            bytes_copy(value,message+offset,size);*value_length=size;return 1;
        }
        offset+=size;
    }
    return 0;
}

static uint16_t dhcp_build(uint8_t *message,uint8_t type,uint32_t xid,uint32_t requested,uint32_t server)
{
    for(uint16_t i=0;i<DHCP_BUFFER_SIZE;i++)message[i]=0;
    message[0]=1;message[1]=1;message[2]=6;put_be32(message+4,xid);
    put_be16(message+10,0x8000);bytes_copy(message+28,local_mac,6);
    put_be32(message+236,0x63825363u);
    uint16_t p=DHCP_OPTIONS_OFFSET;
    message[p++]=53;message[p++]=1;message[p++]=type;
    if(type==3){
        message[p++]=50;message[p++]=4;put_be32(message+p,requested);p+=4;
        message[p++]=54;message[p++]=4;put_be32(message+p,server);p+=4;
    }
    message[p++]=55;message[p++]=4;message[p++]=1;message[p++]=3;message[p++]=6;message[p++]=51;
    message[p++]=12;message[p++]=5;bytes_copy(message+p,(const uint8_t*)"maiOs",5);p+=5;
    message[p++]=255;
    if(p<300)p=300; /* BOOTP/DHCP clients commonly send at least 300 bytes. */
    return p;
}

static int dhcp_wait(uint32_t xid,uint8_t expected,uint8_t *message,uint16_t *message_length,uint32_t *offered_ip,uint32_t *server_id)
{
    uint8_t payload[DHCP_BUFFER_SIZE],option[32];
    udp_packet_t packet;
    for(uint32_t wait=0;wait<2000000;wait++){
        net_poll();
        int received;
        while((received=net_udp_receive(&packet,payload,sizeof(payload)))==1){
            if(packet.source_port!=DHCP_PORT_SERVER||packet.destination_port!=DHCP_PORT_CLIENT||packet.length<DHCP_OPTIONS_OFFSET)continue;
            if(payload[0]!=2||payload[1]!=1||payload[2]!=6||be32(payload+4)!=xid||!bytes_equal(payload+28,local_mac,6))continue;
            uint8_t option_length=sizeof(option);
            if(!dhcp_option(payload,packet.length,53,option,&option_length)||option_length!=1)continue;
            if(option[0]==6)return -1;
            if(option[0]!=expected)continue;
            *offered_ip=be32(payload+16);
            option_length=4;
            if(!dhcp_option(payload,packet.length,54,option,&option_length)||option_length!=4)*server_id=packet.source;
            else *server_id=be32(option);
            bytes_copy(message,payload,packet.length);*message_length=packet.length;
            return 1;
        }
        if(received<0)continue;
    }
    return 0;
}

int net_dhcp_configure(void)
{
    uint8_t message[DHCP_BUFFER_SIZE],reply[DHCP_BUFFER_SIZE];uint16_t reply_length;
    uint32_t xid=0x4D41494Fu,offered_ip=0,server_id=0;
    local_ip=0x0A00020F;subnet_mask=0xFFFFFF00;gateway_ip=0x0A000202;dns_ip=0x0A000203;
    uint16_t length=dhcp_build(message,1,xid,0,0);
    if(!net_udp_send(0,0xFFFFFFFFu,DHCP_PORT_CLIENT,DHCP_PORT_SERVER,message,length))return 0;
    int result=dhcp_wait(xid,2,reply,&reply_length,&offered_ip,&server_id);
    if(result!=1||!offered_ip)return 0;
    length=dhcp_build(message,3,xid,offered_ip,server_id);
    if(!net_udp_send(0,0xFFFFFFFFu,DHCP_PORT_CLIENT,DHCP_PORT_SERVER,message,length))return 0;
    result=dhcp_wait(xid,5,reply,&reply_length,&offered_ip,&server_id);
    if(result!=1||!offered_ip)return 0;

    uint8_t option[32],option_length=sizeof(option);
    local_ip=offered_ip;
    option_length=sizeof(option);
    if(dhcp_option(reply,reply_length,1,option,&option_length)&&option_length==4)subnet_mask=be32(option);
    option_length=sizeof(option);
    if(dhcp_option(reply,reply_length,3,option,&option_length)&&option_length>=4)gateway_ip=be32(option);
    option_length=sizeof(option);
    if(dhcp_option(reply,reply_length,6,option,&option_length)&&option_length>=4)dns_ip=be32(option);
    return 1;
}

static int dns_skip_name(const uint8_t *message,uint16_t length,uint16_t *offset)
{
    uint16_t pos=*offset;
    for(uint16_t steps=0;steps<128;steps++){
        if(pos>=length)return 0;
        uint8_t label=message[pos];
        if((label&0xC0)==0xC0){if(pos+1>=length)return 0;*offset=pos+2;return 1;}
        if(label&0xC0)return 0;
        pos++;
        if(label==0){*offset=pos;return 1;}
        if((uint32_t)pos+label>length)return 0;
        pos+=label;
    }
    return 0;
}

static int net_dns_resolve_once(const char *name,uint32_t *address)
{
    uint8_t query[512]={0},response[IPV4_PAYLOAD_MAX];udp_packet_t packet;
    if(!name||!address)return 0;
    uint16_t id=++dns_id;put_be16(query,id);put_be16(query+2,0x0100);put_be16(query+4,1);
    uint16_t pos=12;const char *label=name;
    while(*label){
        const char *end=label;uint8_t label_length=0;
        while(*end&&*end!='.'){if(label_length==63)return 0;label_length++;end++;}
        if(!label_length||(uint32_t)pos+1u+label_length+5u>sizeof(query))return 0;
        query[pos++]=label_length;
        while(label<end)query[pos++]=(uint8_t)*label++;
        if(*label=='.')label++;
    }
    query[pos++]=0;put_be16(query+pos,1);pos+=2;put_be16(query+pos,1);pos+=2;
    uint16_t source_port=udp_port_seed++;if(udp_port_seed<53000)udp_port_seed=53000;
    if(!net_udp_send(local_ip,dns_ip,source_port,53,query,pos))return 0;

    for(uint32_t wait=0;wait<3000000;wait++){
        net_poll();int received;
        while((received=net_udp_receive(&packet,response,sizeof(response)))==1){
            if(packet.source!=dns_ip||packet.source_port!=53||packet.destination_port!=source_port||packet.length<12)continue;
            uint16_t flags=be16(response+2);
            if(be16(response)!=id||!(flags&0x8000)||(flags&0x0200)||(flags&0x000F))continue;
            uint16_t questions=be16(response+4),answers=be16(response+6),offset=12;
            int valid=1;
            for(uint16_t i=0;i<questions;i++){
                if(!dns_skip_name(response,packet.length,&offset)||offset+4>packet.length){valid=0;break;}
                offset+=4;
            }
            if(!valid)continue;
            for(uint16_t i=0;i<answers;i++){
                if(!dns_skip_name(response,packet.length,&offset)||offset+10>packet.length){valid=0;break;}
                uint16_t type=be16(response+offset),class_code=be16(response+offset+2),rdlength=be16(response+offset+8);
                offset+=10;if((uint32_t)offset+rdlength>packet.length){valid=0;break;}
                if(type==1&&class_code==1&&rdlength==4){*address=be32(response+offset);return 1;}
                offset+=rdlength;
            }
            if(!valid)return 0;
        }
    }
    return 0;
}

/* The TCP client and DNS state are global: while a background job (pacman in
 * the desktop) uses them, other tasks are refused instead of corrupting its
 * connection. */
static volatile unsigned int client_owner_task;
void net_client_reserve(unsigned int task) { client_owner_task = task; }
int net_client_busy(void)
{
    unsigned int owner = client_owner_task;
    return owner && owner != task_current_id();
}

int net_dns_resolve(const char *name,uint32_t *address)
{
    if(net_client_busy())return 0;
    for(uint8_t attempt=0;attempt<3;attempt++)
        if(net_dns_resolve_once(name,address))return 1;
    return 0;
}

void net_get_config(uint32_t *address,uint32_t *mask,uint32_t *gateway)
{
    if(address)*address=local_ip;
    if(mask)*mask=subnet_mask;
    if(gateway)*gateway=gateway_ip;
}

uint32_t net_get_dns(void){return dns_ip;}

#define TCP_HEADER_SIZE 20u
#define TCP_ACK_WAIT_LOOPS 10000000u
#define TCP_SSH_WAIT_TICKS 1000u
#define TCP_SSH_CLOSE_TICKS 20u /* o cliente pode já ter ido embora */

static uint16_t tcp_checksum(uint32_t source,uint32_t destination,const uint8_t *segment,uint16_t length)
{
    uint32_t sum=0;
    uint8_t pseudo[12];
    put_be32(pseudo,source);put_be32(pseudo+4,destination);
    pseudo[8]=0;pseudo[9]=6;put_be16(pseudo+10,length);
    for(uint8_t i=0;i<12;i+=2)sum+=be16(pseudo+i);
    for(uint16_t i=0;i+1<length;i+=2)sum+=be16(segment+i);
    if(length&1)sum+=(uint16_t)segment[length-1]<<8;
    while(sum>>16)sum=(sum&0xffff)+(sum>>16);
    return (uint16_t)~sum;
}

static int tcp_send_segment(uint8_t flags,const uint8_t *payload,uint16_t length)
{
    uint8_t segment[TCP_HEADER_SIZE+TCP_MSS]={0};
    if(!tcp_state.address||length>TCP_MSS||(length&&!payload))return 0;
    uint16_t header_length=(flags&0x02)?24u:TCP_HEADER_SIZE;
    put_be16(segment,tcp_state.local_port);put_be16(segment+2,tcp_state.remote_port);
    put_be32(segment+4,tcp_state.send_sequence);put_be32(segment+8,tcp_state.receive_sequence);
    segment[12]=(uint8_t)((header_length/4)<<4);segment[13]=flags;put_be16(segment+14,4096);
    if(header_length==24){segment[20]=2;segment[21]=4;put_be16(segment+22,TCP_MSS);}
    if(length)bytes_copy(segment+header_length,payload,length);
    uint16_t sum=tcp_checksum(local_ip,tcp_state.address,segment,header_length+length);
    put_be16(segment+16,sum?sum:0xFFFF);
    return net_ipv4_send(tcp_state.address,6,segment,header_length+length);
}

static int tcp_store_received(uint8_t flags,uint32_t sequence,const uint8_t *payload,uint16_t length);

void net_tcp_server_begin(uint16_t port,net_tcp_server_request_ready_fn ready)
{
    if (tcp_server_port != port && !net_tcp_listen_port_available(port)) return;
    if (is_background_http_task()) {
        background_http_queue.head = background_http_queue.tail = background_http_queue.count = 0;
        tcp_state.connected = 0;
    }
    tcp_server_port=port;
    tcp_server_ready=ready;
    tcp_server_stream_mode=0;
    tcp_server_active=-1;
    for(unsigned int i=0;i<TCP_SERVER_BACKLOG;i++)tcp_backlog[i].phase=0;
}

void net_tcp_stream_server_begin(uint16_t port)
{
    tcp_server_port=port;
    tcp_server_ready=0;
    tcp_server_stream_mode=1;
    tcp_server_active=-1;
    for(unsigned int i=0;i<TCP_SERVER_BACKLOG;i++)tcp_backlog[i].phase=0;
}

int net_tcp_server_busy(void) { return tcp_server_port != 0; }

void net_tcp_server_end(void)
{
    tcp_server_port=0;
    tcp_server_ready=0;
    tcp_server_stream_mode=0;
    tcp_server_active=-1;
    for(unsigned int i=0;i<TCP_SERVER_BACKLOG;i++)tcp_backlog[i].phase=0;
}

/* Service pending handshakes and buffer peers while one request is active. */
static void tcp_server_dispatch(const ipv4_packet_t *ip,const uint8_t *data)
{
    if(!tcp_server_port||ip->protocol!=6||ip->length<TCP_HEADER_SIZE)return;
    uint16_t header=(uint16_t)(data[12]>>4)*4;
    if(header<TCP_HEADER_SIZE||header>ip->length||be16(data+2)!=tcp_server_port||
       tcp_checksum(ip->source,ip->destination,data,ip->length)!=0)return;
    uint16_t remote_port=be16(data),length=ip->length-header;
    uint8_t flags=data[13];uint32_t sequence=be32(data+4),ack=be32(data+8);
    uint64_t now=scheduler_ticks();
    tcp_backlog_entry_t *slot=0,*free_slot=0;
    for(unsigned int i=0;i<TCP_SERVER_BACKLOG;i++){
        tcp_backlog_entry_t *item=&tcp_backlog[i];
        if(item->phase&&now-item->last_activity>TCP_SERVER_IDLE_TICKS)item->phase=0;
        if(item->phase&&item->tcp.address==ip->source&&item->tcp.remote_port==remote_port){slot=item;break;}
        if(!item->phase&&!free_slot)free_slot=item;
    }
    if(!slot){
        if(!(flags&0x02)||(flags&0x10)||!free_slot)return;
        slot=free_slot;
        slot->tcp=(tcp_state_t){0};
        slot->tcp.address=ip->source;slot->tcp.remote_port=remote_port;slot->tcp.local_port=tcp_server_port;
        slot->tcp.receive_sequence=sequence+1;slot->tcp.send_sequence=++tcp_sequence_seed;
        slot->phase=1;slot->last_activity=now;slot->peer_window=be16(data+14);
        slot->fin_acked=slot->peer_fin=0;
        tcp_state_t active=tcp_state;tcp_state=slot->tcp;
        int sent=tcp_send_segment(0x12,0,0);
        if(sent){tcp_state.send_sequence++;slot->tcp=tcp_state;}else slot->phase=0;
        tcp_state=active;return;
    }
    slot->last_activity=now;
    if(flags&0x04){slot->phase=0;return;}
    slot->peer_window=be16(data+14);
    tcp_state_t active=tcp_state;tcp_state=slot->tcp;
    if(slot->phase==1){
        if((flags&0x02)&&!(flags&0x10)){
            --tcp_state.send_sequence;(void)tcp_send_segment(0x12,0,0);++tcp_state.send_sequence;
        }else if((flags&0x10)&&ack==tcp_state.send_sequence&&sequence==tcp_state.receive_sequence){
            tcp_state.connected=1;slot->phase=2;
            if(length||(flags&0x01)){
                if(tcp_store_received(flags,sequence,data+header,length)&&(flags&0x01))slot->peer_fin=1;
            }
        }
    }else if(slot->phase==2&&(flags&0x10)&&(length||(flags&0x01))){
        if(tcp_store_received(flags,sequence,data+header,length)&&(flags&0x01))slot->peer_fin=1;
    }else if(slot->phase==3||slot->phase==4){
        if(flags&0x10){
            uint32_t acknowledged=ack-slot->tx_base;
            if(acknowledged<=slot->tx_sent&&acknowledged>slot->tx_acked){
                slot->tx_acked=acknowledged;slot->retries=0;slot->sent_at=now;
            }
            if(slot->phase==4&&ack==slot->tx_base+slot->tx_length+1)slot->fin_acked=1;
        }
        if(flags&0x01){
            if(sequence==tcp_state.receive_sequence){tcp_state.receive_sequence++;slot->peer_fin=1;(void)tcp_send_segment(0x10,0,0);}
            else (void)tcp_send_segment(0x10,0,0);
        }
        if(slot->phase==4&&slot->fin_acked&&slot->peer_fin)slot->phase=0;
    }
    slot->tcp=tcp_state;tcp_state=active;
}

/* Progress output without waiting for any single peer's ACK or receive window.
   Returns how many segments went out. */
static unsigned int tcp_server_progress(void)
{
    unsigned int sent=0;
    uint64_t now=scheduler_ticks();
    for(unsigned int i=0;i<TCP_SERVER_BACKLOG;i++){
        tcp_backlog_entry_t *slot=&tcp_backlog[i];
        if(slot->phase!=3&&slot->phase!=4)continue;
        if(now-slot->last_activity>TCP_SERVER_IDLE_TICKS){slot->phase=0;continue;}
        if(slot->phase==4){
            if(slot->fin_acked)continue;
            if(now-slot->sent_at<TCP_SERVER_RETRY_TICKS)continue;
            if(++slot->retries>8){slot->phase=0;continue;}
            tcp_state_t active=tcp_state;tcp_state=slot->tcp;
            tcp_state.send_sequence=slot->tx_base+slot->tx_length;
            (void)tcp_send_segment(0x11,0,0);tcp_state=active;slot->sent_at=now;
            continue;
        }
        if(slot->tx_acked==slot->tx_length){
            tcp_state_t active=tcp_state;tcp_state=slot->tcp;
            tcp_state.send_sequence=slot->tx_base+slot->tx_length;
            if(tcp_send_segment(0x11,0,0)){
                slot->phase=4;slot->sent_at=now;slot->retries=0;
                slot->tcp.send_sequence=slot->tx_base+slot->tx_length+1;
            }
            tcp_state=active;continue;
        }
        if(slot->tx_sent>slot->tx_acked&&now-slot->sent_at>=TCP_SERVER_RETRY_TICKS){
            if(++slot->retries>8){slot->phase=0;continue;}
            slot->tx_sent=slot->tx_acked;
        }
        uint32_t window=slot->peer_window;
        if(window>TCP_SERVER_SEND_WINDOW)window=TCP_SERVER_SEND_WINDOW;
        uint32_t outstanding=slot->tx_sent-slot->tx_acked;
        if(slot->tx_sent>=slot->tx_length||outstanding>=window)continue;
        uint32_t amount=slot->tx_length-slot->tx_sent;
        if(amount>TCP_MSS)amount=TCP_MSS;
        if(amount>window-outstanding)amount=window-outstanding;
        tcp_state_t active=tcp_state;tcp_state=slot->tcp;
        tcp_state.send_sequence=slot->tx_base+slot->tx_sent;
        if(tcp_send_segment(0x18,slot->response+slot->tx_sent,(uint16_t)amount)){
            if(slot->tx_sent==slot->tx_acked)slot->sent_at=now;
            slot->tx_sent+=amount;
            slot->tcp.send_sequence=slot->tx_base+slot->tx_sent;
            sent++;
        }
        tcp_state=active;
    }
    return sent;
}

/* Returns 1 for a matching valid TCP segment, 0 while no match is queued. */
static int tcp_next_segment(uint8_t *flags,uint32_t *sequence,uint32_t *acknowledgment,
                            uint8_t *payload,uint16_t capacity,uint16_t *length)
{
    uint8_t data[IPV4_PAYLOAD_MAX];ipv4_packet_t ip;
    while(net_ipv4_receive(&ip,data,sizeof(data))==1){
        if(ip.protocol!=6||ip.length<TCP_HEADER_SIZE)continue;
        uint16_t header=(uint16_t)(data[12]>>4)*4;
        if(header<TCP_HEADER_SIZE||header>ip.length)continue;
        if(ip.source!=tcp_state.address||be16(data)!=tcp_state.remote_port||be16(data+2)!=tcp_state.local_port){
            tcp_server_dispatch(&ip,data);continue;
        }
        if(tcp_checksum(ip.source,ip.destination,data,ip.length)!=0)continue;
        uint16_t payload_length=ip.length-header;
        if(payload_length>capacity)return -1;
        *flags=data[13];*sequence=be32(data+4);*acknowledgment=be32(data+8);*length=payload_length;
        if(payload_length)bytes_copy(payload,data+header,payload_length);
        return 1;
    }
    return 0;
}

int net_tcp_accept(uint16_t port)
{
    if(!port||tcp_state.connected)return 0;
    if(tcp_server_port!=port&&!net_tcp_listen_port_available(port))return -1;
    uint8_t data[IPV4_PAYLOAD_MAX];ipv4_packet_t ip;
    for(uint32_t wait=0;wait<100000000u;wait++){
        uint32_t seen=io_event_generation();
        net_poll();
        if(interrupt_pending){tcp_state.connected=0;return -1;}
        if(tcp_server_port==port){
            while(net_ipv4_receive(&ip,data,sizeof(data))==1)tcp_server_dispatch(&ip,data);
            uint64_t now=scheduler_ticks();
            for(unsigned int i=0;i<TCP_SERVER_BACKLOG;i++){
                tcp_backlog_entry_t *item=&tcp_backlog[i];
                if(item->phase&&now-item->last_activity>TCP_SERVER_IDLE_TICKS)item->phase=0;
                /* Stream services accept after the handshake. HTTP services
                   wait for a complete request so a slow sender cannot block others. */
                if(item->phase==2&&(tcp_server_stream_mode||item->tcp.pending_fin||
                   (item->tcp.pending_length&&(!tcp_server_ready||
                    tcp_server_ready(item->tcp.pending,item->tcp.pending_length))))){
                    tcp_state=item->tcp;item->phase=5;tcp_server_active=(int)i;
                    item->tx_length=0;return 1;
                }
            }
            /* Em segundo plano, dorme até chegar um pacote (ou o próximo tick). */
            if(!tcp_server_progress()){
                if(ssh_wait(seen)){tcp_state.connected=0;return -1;}
                if(is_background_http_task())io_event_wait(seen,scheduler_ticks()+1u);
            }
            continue;
        }
        if(ssh_wait(seen))return -1;
        while(net_ipv4_receive(&ip,data,sizeof(data))==1){
            if(ip.protocol!=6||ip.length<TCP_HEADER_SIZE)continue;
            uint16_t header=(uint16_t)(data[12]>>4)*4;
            if(header<TCP_HEADER_SIZE||header>ip.length||be16(data+2)!=port||
               !(data[13]&0x02)||(data[13]&0x10)||tcp_checksum(ip.source,ip.destination,data,ip.length)!=0)continue;
            tcp_state.address=ip.source;tcp_state.remote_port=be16(data);tcp_state.local_port=port;
            tcp_state.receive_sequence=be32(data+4)+1;tcp_state.send_sequence=++tcp_sequence_seed;
            tcp_state.pending_length=0;tcp_state.pending_fin=0;tcp_state.connected=0;
            if(!tcp_send_segment(0x12,0,0))return 0;
            tcp_state.send_sequence++;
            uint64_t ssh_deadline=scheduler_ticks()+TCP_SSH_WAIT_TICKS;
            for(uint32_t ackwait=0;ackwait<3000000u;ackwait++){
                uint32_t seen_ack=io_event_generation();
                net_poll();
                if(maios_background_ssh_context()&&(ssh_wait(seen_ack)||scheduler_ticks()>=ssh_deadline))return 0;
                uint8_t flags,payload[TCP_MSS];uint16_t length;uint32_t seq,ack;
                if(interrupt_pending){tcp_state.connected=0;return -1;}
                int next=tcp_next_segment(&flags,&seq,&ack,payload,sizeof(payload),&length);
                if(next==1&&(flags&0x04))return 0;
                if(next==1&&(flags&0x10)&&ack==tcp_state.send_sequence&&seq==tcp_state.receive_sequence){
                    if(length&&!tcp_store_received(flags,seq,payload,length))return 0;
                    tcp_state.connected=1;return 1;
                }
            }
            return 0;
        }
    }
    return 0;
}

static int tcp_store_received(uint8_t flags,uint32_t sequence,const uint8_t *payload,uint16_t length)
{
    if(sequence!=tcp_state.receive_sequence){
        (void)tcp_send_segment(0x10,0,0);
        return 0;
    }
    if(length>sizeof(tcp_state.pending)-tcp_state.pending_length)return 0;
    if(length){
        for(uint16_t i=0;i<length;i++)tcp_state.pending[tcp_state.pending_length+i]=payload[i];
        tcp_state.pending_length+=length;tcp_state.receive_sequence+=length;
    }
    if(flags&0x01){tcp_state.pending_fin=1;tcp_state.receive_sequence++;}
    if(length||(flags&0x01))(void)tcp_send_segment(0x10,0,0);
    return 1;
}

static int tcp_take_pending(uint8_t *data,uint16_t capacity,uint16_t *length)
{
    if(tcp_state.pending_length){
        uint16_t count=tcp_state.pending_length<capacity?tcp_state.pending_length:capacity;
        for(uint16_t i=0;i<count;i++)data[i]=tcp_state.pending[i];
        for(uint16_t i=count;i<tcp_state.pending_length;i++)tcp_state.pending[i-count]=tcp_state.pending[i];
        tcp_state.pending_length-=count;*length=count;return 1;
    }
    if(tcp_state.pending_fin){tcp_state.pending_fin=0;*length=0;return 2;}
    return 0;
}

/* ssh_ticks: quanto o SSH espera, que não gira (ver ssh_wait). */
static int tcp_wait_ack(uint32_t expected,uint64_t ssh_ticks)
{
    uint8_t payload[TCP_MSS],flags;uint16_t length;uint32_t sequence,acknowledgment;
    uint64_t ssh_deadline=scheduler_ticks()+ssh_ticks;
    for(uint32_t wait=0;wait<TCP_ACK_WAIT_LOOPS;wait++){
        uint32_t seen=io_event_generation();
        net_poll();
        /* Um sinal comum não corta o envio no meio; só o prazo. */
        if(maios_background_ssh_context()){
            if(interrupt_pending||scheduler_ticks()>=ssh_deadline)return 0;
            if(!background_ssh_queue.count)io_event_wait(seen,scheduler_ticks()+1u);
        }
        int next;
        while((next=tcp_next_segment(&flags,&sequence,&acknowledgment,payload,sizeof(payload),&length))!=0){
            if(next<0){tcp_send_error=NET_TCP_SEND_ERROR_BAD_ACK_DATA;continue;}
            if(flags&0x04){tcp_send_error=NET_TCP_SEND_ERROR_RESET;return -1;}
            if((flags&0x10)&&acknowledgment==expected){
                if(length||(flags&0x01)){
                    if(!tcp_store_received(flags,sequence,payload,length)){tcp_send_error=NET_TCP_SEND_ERROR_BAD_ACK_DATA;return -1;}
                }
                return 1;
            }
            if(flags&0x01){tcp_state.receive_sequence=sequence+length+1;(void)tcp_send_segment(0x10,0,0);tcp_send_error=NET_TCP_SEND_ERROR_FIN;return -1;}
        }
    }
    return 0;
}

int net_tcp_connect(uint32_t destination,uint16_t port)
{
    tcp_connect_error=NET_TCP_CONNECT_ERROR_NONE;
    if(!destination||!port||net_client_busy())return 0;
    if(destination>>24==127)destination=local_ip; /* loopback: ver loop_send */
    tcp_state.address=destination;tcp_state.remote_port=port;
    tcp_state.local_port=tcp_port_seed++;if(tcp_port_seed<49152)tcp_port_seed=49152;
    tcp_state.send_sequence=++tcp_sequence_seed;tcp_state.connected=0;
    tcp_state.pending_length=0;tcp_state.pending_fin=0;
    if(!tcp_send_segment(0x02,0,0)){
        tcp_connect_error=NET_TCP_CONNECT_ERROR_FRAME;
        return 0;
    }
    tcp_state.send_sequence++;
    uint8_t payload[TCP_MSS],flags;uint16_t length;uint32_t sequence,acknowledgment;
    for(uint8_t attempt=0;attempt<3;attempt++){
        if(attempt && !tcp_send_segment(0x02,0,0)){
            tcp_connect_error=NET_TCP_CONNECT_ERROR_FRAME;
            return 0;
        }
        for(uint32_t wait=0;wait<3000000;wait++){
            net_poll();
            while(tcp_next_segment(&flags,&sequence,&acknowledgment,payload,sizeof(payload),&length)==1){
                if(flags&0x04){tcp_connect_error=NET_TCP_CONNECT_ERROR_RESET;return 0;}
                if((flags&0x12)==0x12&&acknowledgment==tcp_state.send_sequence){
                    tcp_state.receive_sequence=sequence+1;
                    if((length||(flags&0x01))&&!tcp_store_received(flags,sequence+1,payload,length))return 0;
                    if(!length&&!(flags&0x01)&&!tcp_send_segment(0x10,0,0)){
                        tcp_connect_error=NET_TCP_CONNECT_ERROR_FRAME;
                        return 0;
                    }
                    tcp_state.connected=1;return 1;
                }
            }
        }
    }
    tcp_connect_error=NET_TCP_CONNECT_ERROR_TIMEOUT;
    return 0;
}

int net_tcp_send(const uint8_t *data,uint16_t length)
{
    tcp_send_error=NET_TCP_SEND_ERROR_NONE;
    if(!tcp_state.connected||!data||!length||length>TCP_MSS)return 0;
    if(tcp_server_port&&tcp_server_active>=0){
        if(tcp_server_stream_mode){
            if(!tcp_send_segment(0x18,data,length)){
                tcp_send_error=NET_TCP_SEND_ERROR_FRAME;
                return 0;
            }
            uint32_t expected=tcp_state.send_sequence+length;
            tcp_state.send_sequence=expected;
            if(tcp_wait_ack(expected,TCP_SSH_WAIT_TICKS)!=1){
                if(tcp_send_error==NET_TCP_SEND_ERROR_NONE)
                    tcp_send_error=NET_TCP_SEND_ERROR_ACK_TIMEOUT;
                return 0;
            }
            return 1;
        }
        tcp_backlog_entry_t *slot=&tcp_backlog[tcp_server_active];
        if(slot->tx_length+length>TCP_SERVER_RESPONSE_MAX)return 0;
        bytes_copy(slot->response+slot->tx_length,data,length);
        slot->tx_length+=length;
        return 1;
    }
    if(!tcp_send_segment(0x18,data,length)){tcp_send_error=NET_TCP_SEND_ERROR_FRAME;return 0;}
    /* The TLS byte-stream writer completes when the NIC accepted the frame;
       peer ACKs and incoming data are handled by the receive path. */
    tcp_state.send_sequence+=length;
    return 1;
}

static int tcp_receive(uint8_t *data,uint16_t capacity,uint16_t *length,
                       uint32_t poll_limit)
{
    tcp_read_error=NET_TCP_READ_ERROR_NONE;
    if(!tcp_state.connected||!data||!capacity||!length){tcp_read_error=NET_TCP_READ_ERROR_RESET;return -1;}
    int pending=tcp_take_pending(data,capacity,length);
    if(pending){if(pending==2)tcp_read_error=NET_TCP_READ_ERROR_FIN;return pending==1?1:0;}
    uint8_t flags,payload[TCP_MSS];uint16_t received;uint32_t sequence,acknowledgment;
    for(uint32_t wait=0;wait<poll_limit;wait++){
        net_poll();
        if(interrupt_pending){tcp_read_error=NET_TCP_READ_ERROR_TIMEOUT;return -2;}
        int next;
        while((next=tcp_next_segment(&flags,&sequence,&acknowledgment,payload,
                                     sizeof(payload),&received))!=0){
            if(next<0){tcp_read_error=NET_TCP_READ_ERROR_OVERSIZE;continue;}
            if(flags&0x04){tcp_read_error=NET_TCP_READ_ERROR_RESET;return -1;}
            if((flags&0x10)&&(received||(flags&0x01))){
                if(!tcp_store_received(flags,sequence,payload,received))tcp_read_error=NET_TCP_READ_ERROR_BAD_SEQUENCE;
            }
            pending=tcp_take_pending(data,capacity,length);
            if(pending){if(pending==2)tcp_read_error=NET_TCP_READ_ERROR_FIN;return pending==1?1:0;}
        }
    }
    if(tcp_read_error==NET_TCP_READ_ERROR_NONE)tcp_read_error=NET_TCP_READ_ERROR_TIMEOUT;
    return 0;
}

int net_tcp_receive(uint8_t *data,uint16_t capacity,uint16_t *length)
{
    return tcp_receive(data,capacity,length,10000000);
}

/* A conexão do SSH tem algo a ler (talvez só um ACK: aí a leitura não traz nada). */
int net_tcp_receive_ready(void)
{
    net_poll();
    return !tcp_state.connected||tcp_state.pending_length||tcp_state.pending_fin||background_ssh_queue.count;
}

int net_tcp_receive_nowait(uint8_t *data,uint16_t capacity,uint16_t *length)
{
    int result=tcp_receive(data,capacity,length,1);
    return result==0 && tcp_read_error==NET_TCP_READ_ERROR_FIN ? 2 : result;
}

int net_tcp_close(void)
{
    if(!tcp_state.connected)return 0;
    if(tcp_server_port&&tcp_server_active>=0){
        tcp_backlog_entry_t *slot=&tcp_backlog[tcp_server_active];
        if(tcp_server_stream_mode){
            int sent=tcp_send_segment(0x11,0,0);
            if(sent){
                tcp_state.send_sequence++;
                sent=tcp_wait_ack(tcp_state.send_sequence,TCP_SSH_CLOSE_TICKS)==1;
            }
            slot->phase=0;
            tcp_server_active=-1;
            tcp_state.connected=0;
            return sent;
        }
        slot->tcp=tcp_state;slot->tx_base=tcp_state.send_sequence;
        slot->tx_sent=slot->tx_acked=0;slot->phase=3;slot->retries=0;
        slot->last_activity=slot->sent_at=scheduler_ticks();
        tcp_server_active=-1;tcp_state.connected=0;
        return 1;
    }
    if(!tcp_send_segment(0x11,0,0)){tcp_state.connected=0;return 0;}
    tcp_state.send_sequence++;int result=tcp_wait_ack(tcp_state.send_sequence,TCP_SSH_CLOSE_TICKS);
    tcp_state.connected=0;return result==1;
}

void net_tcp_peer(uint32_t *address,uint16_t *port)
{
    if(address)*address=tcp_state.address;
    if(port)*port=tcp_state.remote_port;
}
