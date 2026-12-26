/* Comandos curl e https. */
#include "console.h"
#include "gui.h"
#include "net.h"
#include "shell.h"
#include "system.h"

void print_https_failure(void)
{
    int failure=net_https_last_error();
    if(net_client_busy()){print("Rede ocupada pelo pacman em outro terminal; aguarde.\n");return;}
    if(pacman_job_current()&&pacman_job_cancel){print("Download cancelado (Ctrl+C).\n");return;}
    if(failure==NET_HTTPS_ERROR_DNS)print("Falha DNS ao resolver o host.\n");
    else if(failure==NET_HTTPS_ERROR_TCP){
        int error=net_tcp_last_connect_error();
        print("Falha na conexao TCP porta 443");
        if(error==NET_TCP_CONNECT_ERROR_FRAME)print(" (placa recusou o envio do SYN)");
        else if(error==NET_TCP_CONNECT_ERROR_RESET)print(" (host remoto recusou a conexao)");
        else if(error==NET_TCP_CONNECT_ERROR_TIMEOUT)print(" (timeout aguardando SYN-ACK; confira a rede do QEMU)");
        put_char('.');put_char('\n');
    }
    else if(failure==NET_HTTPS_ERROR_CLOCK)print("Relogio RTC invalido para validar certificados.\n");
    else if(failure==NET_HTTPS_ERROR_RANDOM)print("RDRAND indisponivel para iniciar TLS.\n");
    else if(failure==NET_HTTPS_ERROR_TLS){
        int direction=net_https_last_io_direction();
        print("I/O TCP do TLS falhou na ");print(direction==1?"leitura":"escrita");
        if(direction==2){
            int tcp_error=net_tcp_last_send_error();
            if(tcp_error==NET_TCP_SEND_ERROR_FRAME)print(" (placa recusou o envio)");
            else if(tcp_error==NET_TCP_SEND_ERROR_RESET)print(" (servidor enviou RST)");
            else if(tcp_error==NET_TCP_SEND_ERROR_FIN)print(" (servidor encerrou a conexao)");
            else if(tcp_error==NET_TCP_SEND_ERROR_ACK_TIMEOUT)print(" (ACK nao chegou apos retransmissoes)");
            else if(tcp_error==NET_TCP_SEND_ERROR_BAD_ACK_DATA)print(" (segmento recebido invalido ou fora de ordem)");
        }else if(direction==1){
            int tcp_error=net_https_last_tcp_read_error();
            if(tcp_error==NET_TCP_READ_ERROR_TIMEOUT)print(" (tempo de espera esgotado sem dados)");
            else if(tcp_error==NET_TCP_READ_ERROR_RESET)print(" (servidor enviou RST)");
            else if(tcp_error==NET_TCP_READ_ERROR_FIN)print(" (servidor encerrou a conexao)");
            else if(tcp_error==NET_TCP_READ_ERROR_BAD_SEQUENCE)print(" (segmento recebido fora de ordem)");
            else if(tcp_error==NET_TCP_READ_ERROR_OVERSIZE)print(" (segmento maior que o buffer TCP)");
        }
        print("; erro BearSSL ");print_u32((uint32_t)net_https_last_tls_error());put_char('.');put_char('\n');
    }else if(failure==NET_HTTPS_ERROR_HTTP)print("Resposta recebida, mas HTTP estava incompleto ou malformado.\n");
    else print("Falha HTTPS sem detalhe disponivel.\n");
}

int parse_https_target(char *target,char *separate_path,char host[256],const char **path)
{
    if(!target||!*target)return 0;
    if(starts_with(target,"https://"))target+=8;
    char *embedded_path=target;
    while(*embedded_path&&*embedded_path!='/')embedded_path++;
    uint16_t length=(uint16_t)(embedded_path-target);
    if(!length||length>253)return 0;
    for(uint16_t i=0;i<length;i++)host[i]=target[i];
    host[length]='\0';
    *path=separate_path&&*separate_path?separate_path:(*embedded_path?embedded_path:"/");
    return 1;
}

typedef struct {uint32_t total;uint16_t shown;} https_display_t;

static int https_display_sink(const uint8_t *data,uint16_t length,void *context)
{
    https_display_t *display=context;
    for(uint16_t i=0;i<length;i++){
        uint8_t ch=data[i];
        if(display->shown<2048){
            if(ch=='\r'){}
            else if(ch=='\n'){put_char('\n');display->shown++;}
            else if(ch=='\t'){put_char(' ');display->shown++;}
            else if(ch>=0x20&&ch<0x7F){put_char((char)ch);display->shown++;}
        }
    }
    display->total+=length;
    return 1;
}

int https_file_sink(const uint8_t *data,uint16_t length,void *context)
{
    https_file_writer_t *writer=context;
    if(writer->total>0x7FFFFFFFu-length){writer->failed=1;return 0;}
    for(uint16_t i=0;i<length;i++){
        writer->block[writer->used++]=data[i];
        if(writer->used==sizeof(writer->block)){
            if(!ext4_write_block(writer->block_index,writer->block,sizeof(writer->block))){writer->failed=1;return 0;}
            writer->block_index++;writer->used=0;
        }
    }
    writer->total+=length;return 1;
}

uint32_t https_file_finish(https_file_writer_t *writer)
{
    uint32_t size=writer->block_index*1024u;
    if(writer->used&&!writer->failed){
        if(ext4_write_block(writer->block_index,writer->block,writer->used))size+=writer->used;
        else writer->failed=1;
    }
    if(!writer->failed)size=writer->total;
    (void)ext4_write_finish(size);
    return size;
}

static void command_curl(char *command)
{
    char *cursor=command+5,*first=next_argument(&cursor),*filename=0,*target=0;
    if(first&&streq(first,"-o")){
        filename=next_argument(&cursor);
        target=next_argument(&cursor);
    }else target=first;
    char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
    https_display_t display={0,0};https_file_writer_t writer={0};
    if(!network_stack_ready)print("Rede indisponivel.\n");
    else if(!target||(filename&&!valid_file_name(filename))||next_argument(&cursor)||
            !starts_with(target,"https://")||!parse_https_target(target,0,host,&path))
        print("Uso: curl [-o ARQUIVO] https://HOST/CAMINHO\n");
    else if(filename&&!disk_ready)print("Disco indisponivel.\n");
    else if(filename&&!ext4_write_begin(filename))print("Nao foi possivel abrir o arquivo no ext4.\n");
    else {
        print("Conectando via HTTPS a ");print(host);print("...\n");
        int ok=net_https_request(host,path,"GET",0,0,0,
            filename?https_file_sink:https_display_sink,
            filename?(void *)&writer:(void *)&display,&response_length,&status);
        uint32_t saved=filename?https_file_finish(&writer):0;
        if(!ok)print_https_failure();
        else if(filename&&writer.failed)print("Download incompleto; arquivo parcial preservado.\n");
        else if(filename){print("HTTP ");print_u32(status);print("; salvos ");print_u32(saved);print(" bytes em ");print(filename);put_char('\n');}
        else {
            put_char('\n');
            if(response_length>display.shown)print("Exibidos no maximo 2048 caracteres imprimiveis.\n");
        }
    }
}

static void command_https_post(char *command)
{
    if(!network_stack_ready)print("Rede indisponivel.\n");
    else {
        char *cursor=command+11,*target=next_argument(&cursor),*path_arg=next_argument(&cursor);
        while(*cursor==' ')cursor++;
        char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
        https_display_t display={0,0};
        if(!target||!path_arg||!*cursor||!parse_https_target(target,path_arg,host,&path))
            print("Uso: https-post HOST CAMINHO CORPO\n");
        else {
            print("Resposta HTTPS POST:\n");
            int ok=net_https_request(host,path,"POST","Content-Type: application/x-www-form-urlencoded\r\n",
                (const uint8_t *)cursor,(uint32_t)str_length(cursor),https_display_sink,&display,&response_length,&status);
            if(!ok)print_https_failure();
            else {print("\nHTTP ");print_u32(status);print("; corpo recebido: ");print_u32(response_length);print(" bytes.\n");
                if(response_length>display.total)print("Resposta truncada na exibicao.\n");}
        }
    }
}

static void command_https_save(char *command)
{
    if(!network_stack_ready)print("Rede indisponivel.\n");
    else if(!disk_ready)print("Disco indisponivel.\n");
    else {
        char *cursor=command+11,*target=next_argument(&cursor),*path_arg=next_argument(&cursor),*filename=next_argument(&cursor);
        char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
        https_file_writer_t writer={0};
        if(!target||!path_arg||!filename||next_argument(&cursor)||!valid_file_name(filename)||
           !parse_https_target(target,path_arg,host,&path))
            print("Uso: https-save HOST CAMINHO ARQUIVO\n");
        else if(!ext4_write_begin(filename))print("Nao foi possivel abrir o arquivo no ext4.\n");
        else {
            int ok=net_https_request(host,path,"GET",0,0,0,https_file_sink,&writer,&response_length,&status);
            uint32_t saved=https_file_finish(&writer);
            if(!ok)print_https_failure();
            else if(writer.failed)print("Download HTTPS incompleto; arquivo parcial preservado.\n");
            else {print("HTTP ");print_u32(status);print("; salvos ");print_u32(saved);print(" bytes em ");print(filename);put_char('\n');}
        }
    }
}

static void command_https(char *command)
{
    if(!network_stack_ready)print("Rede indisponivel.\n");
    else {
        char *cursor=command+6,*target=next_argument(&cursor),*path_arg=next_argument(&cursor);
        char host[256];const char *path;uint32_t response_length=0;uint16_t status=0;
        https_display_t display={0,0};
        if(!target||next_argument(&cursor)||!parse_https_target(target,path_arg,host,&path)){
            print("Uso: https HOST [CAMINHO]\n");return;
        }
        print("Conectando via HTTPS a ");print(host);print("...\nCorpo da resposta:\n");
        if(!net_https_request(host,path,"GET",0,0,0,https_display_sink,&display,&response_length,&status))
            print_https_failure();
        else {
            put_char('\n');print("HTTP ");print_u32(status);print("; corpo recebido: ");print_u32(response_length);print(" bytes.\n");
            if(response_length>display.shown)print("Exibidos no maximo 2048 caracteres imprimiveis.\n");
        }
    }
}

const shell_command_t https_commands[] = {
    {"curl ", command_curl, 0},
    {"curl", 0, "Uso: curl [-o ARQUIVO] https://HOST/CAMINHO\n"},
    {"https-post ", command_https_post, 0},
    {"https-save ", command_https_save, 0},
    {"https ", command_https, 0},
    {"https", 0, "Uso: https HOST [CAMINHO] (exemplo: https google.com.br /)\n"},
    {0, 0, 0}
};
