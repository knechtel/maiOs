/* Comandos de rede: ifconfig, ping, dhcp, dns e tcp. */
#include "console.h"
#include "net.h"
#include "shell.h"
#include "system.h"

static void command_ifconfig(char *command)
{
    (void)command;
    if (network_stack_ready) {
        uint32_t address,mask,gateway;
        net_get_config(&address,&mask,&gateway);
        print("IPv4: ");print_ipv4(address);print("  mascara: ");print_ipv4(mask);
        print("  gateway: ");print_ipv4(gateway);print("  DNS: ");print_ipv4(net_get_dns());put_char('\n');
    } else print("Rede indisponivel.\n");
}

static void command_ping(char *command)
{
    if (!network_stack_ready) print("Rede indisponivel.\n");
    else {
        uint32_t destination,gateway;
        net_get_config(0,0,&gateway);
        if (streq(command,"ping")) destination=gateway;
        else {
            char *host=command+5;
            if(starts_with(host,"http://"))host+=7;
            else if(starts_with(host,"https://"))host+=8;
            for(char *end=host;*end;end++){
                if(*end=='/'||*end=='?'||*end=='#'){*end='\0';break;}
            }
            if(!parse_ipv4(host,&destination)){
                print("Resolvendo ");print(host);print("...\n");
                if(!net_dns_resolve(host,&destination)){
                    print("Falha no DNS. Verifique a rede e tente: ping www.google.com.br\n");
                    return;
                }
                print(host);print(" -> ");print_ipv4(destination);put_char('\n');
            }
        }
        print("PING ");print_ipv4(destination);print(" ...\n");
        int result=net_ping(destination);
        if(result==1){print("Resposta ICMP de ");print_ipv4(destination);print(": 32 bytes\n");}
        else if(result==0){print("Tempo esgotado aguardando resposta.\n");}
        else print("Falha ao enviar o pedido ICMP.\n");
    }
}

static void command_dhcp(char *command)
{
    (void)command;
    if (!network_stack_ready) print("Rede indisponivel.\n");
    else if (net_dhcp_configure()) print("Configuracao recebida por DHCP.\n");
    else print("DHCP falhou; configuracao anterior mantida.\n");
}

static void command_dns(char *command)
{
    if (!network_stack_ready) print("Rede indisponivel.\n");
    else {
        uint32_t address;
        if (net_dns_resolve(command + 4, &address)) { print(command + 4);print(" -> ");print_ipv4(address);put_char('\n'); }
        else print("Falha na consulta DNS (registro A).\n");
    }
}

static void command_tcp(char *command)
{
    char *ip_text=command+4,*port_text=ip_text;
    while(*port_text&&*port_text!=' ')port_text++;
    if(*port_text)*port_text++='\0';
    uint32_t address;uint16_t port;
    if(!network_stack_ready)print("Rede indisponivel.\n");
    else if(!*port_text||!parse_ipv4(ip_text,&address)||!parse_port(port_text,&port))
        print("Uso: tcp IP PORT (exemplo: tcp 10.0.2.2 80)\n");
    else {
        print("TCP conectando a ");print_ipv4(address);put_char(':');
        put_char((char)('0'+(port/10000)%10));put_char((char)('0'+(port/1000)%10));
        put_char((char)('0'+(port/100)%10));put_char((char)('0'+(port/10)%10));put_char((char)('0'+port%10));print(" ...\n");
        if(net_tcp_connect(address,port)){
            print("Handshake TCP concluido.\n");
            if(!net_tcp_close())print("Aviso: encerramento TCP nao confirmado.\n");
        } else print("Falha ao conectar (porta fechada ou tempo esgotado).\n");
    }
}

const shell_command_t net_commands[] = {
    {"ifconfig", command_ifconfig, 0},
    {"ping", command_ping, 0},
    {"ping ", command_ping, 0},
    {"dhcp", command_dhcp, 0},
    {"dns ", command_dns, 0},
    {"dns", 0, "Uso: dns NOME\n"},
    {"tcp ", command_tcp, 0},
    {"tcp", 0, "Uso: tcp IP PORT\n"},
    {0, 0, 0}
};
