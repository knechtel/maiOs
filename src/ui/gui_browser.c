/* Navegador HTTP simples embutido no desktop. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "gui_clipboard.h"
#include "net.h"
#include "system.h"

/* Columns and rows of text in a window w x h; 80x23 at 500x340. */
static size_t browser_columns(int w){return w<80?10:(size_t)(w-20)/6;}
static size_t browser_rows(int h){return h<130?2:(size_t)(h-110)/10;}

char gui_browser_url[256];
char gui_browser_response[16385];
char gui_browser_text[16385];
size_t gui_browser_length, gui_browser_scroll;
const char *gui_browser_status = "Digite um endereco HTTP e pressione Enter.";
static char gui_browser_http_status[9] = "HTTP 000";

/* The whole address is selected (typing replaces it), or a piece of the page. */
static int browser_url_selected, browser_selecting;
static size_t browser_anchor, browser_end;

/* Moves to the next character: where text[0] is drawn, wrapped at columns. */
static void browser_wrap(char c,size_t columns,size_t *row,size_t *col){
 if(c!='\n'&&*col==columns){++*row;*col=0;}
}
static void browser_advance(char c,size_t *row,size_t *col){
 if(c=='\n'){++*row;*col=0;}else ++*col;
}

static size_t browser_last_row(size_t columns){
 size_t row=0,col=0;
 for(const char *p=gui_browser_text;*p;++p){browser_wrap(*p,columns,&row,&col);browser_advance(*p,&row,&col);}
 return row;
}

/* Offset in the page of the character boundary nearest to a point. */
static size_t browser_offset_at(int x,int y){
 int cx,cy,cw,ch;gui_content_bounds(5,&cx,&cy,&cw,&ch);
 size_t columns=browser_columns(cw),row=0,col=0,i=0;
 int target_col=(x-cx-10+3)/6;
 long target_row=(long)gui_browser_scroll+(y<cy+84?-1:(y-cy-84)/10);
 if(target_row<0)return 0;
 for(;gui_browser_text[i];++i){
  browser_wrap(gui_browser_text[i],columns,&row,&col);
  if((long)row>target_row)break;
  if((long)row==target_row&&((int)col>=target_col||gui_browser_text[i]=='\n'))break;
  browser_advance(gui_browser_text[i],&row,&col);
 }
 return i;
}

int gui_browser_select_start(int x,int y){
 int cx,cy,cw,ch;gui_content_bounds(5,&cx,&cy,&cw,&ch);
 browser_url_selected=0;browser_anchor=browser_end=0;
 if(y>=cy+38&&y<cy+62){browser_url_selected=gui_browser_length&&x<cx+cw-GUI_BROWSER_SLASH_RIGHT;return 0;}
 if(y<cy+80||y>=cy+ch-24)return 0;
 browser_anchor=browser_end=browser_offset_at(x,y);browser_selecting=1;
 return 1;
}

int gui_browser_select_update(int x,int y){
 if(!browser_selecting)return 0;
 if(!(gui_mouse_buttons&1)){browser_selecting=0;return 0;}
 int cx,cy,cw,ch,scrolled=0;gui_content_bounds(5,&cx,&cy,&cw,&ch);
 size_t rows=browser_rows(ch);
 if(y<cy+84&&gui_browser_scroll){--gui_browser_scroll;scrolled=1;}
 else if(y>=cy+84+(int)rows*10&&gui_browser_scroll+rows<=browser_last_row(browser_columns(cw))){++gui_browser_scroll;scrolled=1;}
 size_t offset=browser_offset_at(x,y);
 if(offset==browser_end)return scrolled;
 browser_end=offset;
 return 1;
}

static void browser_copy(void){
 if(browser_anchor!=browser_end){
  size_t from=browser_anchor<browser_end?browser_anchor:browser_end;
  clipboard_set(gui_browser_text+from,browser_anchor+browser_end-2*from);
 }else if(browser_url_selected)clipboard_set(gui_browser_url,gui_browser_length);
}

/* The address has no spaces, and only its first line counts. */
static void browser_paste(void){
 size_t offset=0;int c;
 while((c=clipboard_next(&offset))>=0){
  if(c==' '||c=='\t'||(c=='\n'&&!gui_browser_length))continue;
  if(c=='\n'||gui_browser_length>=sizeof(gui_browser_url)-1)break;
  gui_browser_url[gui_browser_length++]=c<127?(char)c:'?';
 }
 gui_browser_url[gui_browser_length]=0;
}

void gui_browser_fetch(void)
{
 const char *url=gui_browser_url;
 char host[256], authority[256], request[640];
 uint32_t address;
 uint16_t port=80;
 size_t n=0;
 gui_browser_scroll=0;
 gui_browser_text[0]=0;
 browser_url_selected=browser_selecting=0;browser_anchor=browser_end=0;
 gui_browser_status="Endereco HTTP invalido.";
 if(starts_with(url,"https://")){
  gui_browser_status="Este navegador aceita apenas HTTP.";
  return;
 }
 if(starts_with(url,"http://"))url+=7;
 while(url[n]&&url[n]!='/'&&url[n]!='?'&&url[n]!='#'){
  char c=url[n];
  if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
       c=='.'||c=='-'||c==':'))return;
  authority[n]=host[n]=c;
  ++n;
 }
 if(!n||host[0]==':')return;
 authority[n]=host[n]=0;
 for(size_t i=0;i<n;++i){
  if(host[i]!=':')continue;
  host[i]=0;
  if(!parse_port(host+i+1,&port))return;
  break;
 }
 const char *path=url+n;
 size_t length=0;
 const char *part="GET ";
 while(*part)request[length++]=*part++;
 if(*path!='/')request[length++]='/';
 while(*path&&*path!='#'){
  if((unsigned char)*path<=32||(unsigned char)*path>=127)return;
  request[length++]=*path++;
 }
 part=" HTTP/1.0\r\nHost: ";
 while(*part)request[length++]=*part++;
 part=authority;
 while(*part)request[length++]=*part++;
 part="\r\nConnection: close\r\nAccept: text/html, text/plain\r\n\r\n";
 while(*part)request[length++]=*part++;

 gui_browser_status="Rede indisponivel.";
 if(!network_stack_ready)return;
 gui_browser_status="A rede esta ocupada.";
 if(net_tcp_server_busy())return;
 net_clear_interrupt();
 gui_browser_status="Falha ao resolver o endereco.";
 if(!parse_ipv4(host,&address)&&!net_dns_resolve(host,&address))return;
 gui_browser_status="Falha na conexao HTTP.";
 if(!net_tcp_connect(address,port))return;

 size_t used=0;
 int complete=0;
 if(net_tcp_send((const uint8_t *)request,(uint16_t)length)){
  while(used<sizeof(gui_browser_response)-1){
   uint16_t received=0;
   int result=net_tcp_receive((uint8_t *)gui_browser_response+used,
                             sizeof(gui_browser_response)-1-used,&received);
   if(result!=1){
    complete=net_tcp_last_read_error()==NET_TCP_READ_ERROR_FIN;
    break;
   }
   used+=received;
  }
 }
 (void)net_tcp_close();
 net_clear_interrupt();
 if(!used)return;

 char *response=gui_browser_response;
 response[used]=0;
 gui_browser_status="Resposta HTTP invalida.";
 if(used<12||!starts_with(response,"HTTP/1.")||response[8]!=' ')return;
 for(int i=0;i<3;++i){
  if(response[9+i]<'0'||response[9+i]>'9')return;
  gui_browser_http_status[5+i]=response[9+i];
 }
 char *body=response;
 while(*body&&!starts_with(body,"\r\n\r\n"))++body;
 if(!*body)return;
 *body=0;
 body+=4;
 int html=0, unsupported=0;
 for(char *line=response;*line;){
  char *end=line;
  while(*end&&*end!='\r')++end;
  char *value=line;
  while(value<end&&*value!=':'){
   if(*value>='A'&&*value<='Z')*value+='a'-'A';
   ++value;
  }
  if(value<end){
   ++value;
   while(value<end&&(*value==' '||*value=='\t'))++value;
   if(starts_with(line,"content-type:")){
    html=starts_with(value,"text/html");
    if(!html&&!starts_with(value,"text/plain"))unsupported=1;
   }
   if(starts_with(line,"transfer-encoding:")||
      (starts_with(line,"content-encoding:")&&!starts_with(value,"identity")))
    unsupported=1;
  }
  if(!*end)break;
  if(end[1]!='\n')return;
  line=end+2;
 }
 if(unsupported){
  gui_browser_status="Formato HTTP nao suportado.";
  return;
 }

 size_t out=0;
 const char *hidden=0;
 while(*body){
  if(html&&*body=='<'){
   if(starts_with(body,"<!--")){
    body+=4;
    while(*body&&!starts_with(body,"-->"))++body;
    if(*body)body+=3;
    continue;
   }
   if(hidden){
    if(starts_with(body,hidden))hidden=0;
   }else if(starts_with(body,"<script"))hidden="</script";
   else if(starts_with(body,"<style"))hidden="</style";
   else if(starts_with(body,"<head>"))hidden="</head";
   else if(out&&gui_browser_text[out-1]!='\n'&&
           (starts_with(body,"</p>")||starts_with(body,"</div>")||
            starts_with(body,"</li>")||starts_with(body,"</h")||
            starts_with(body,"<br")))gui_browser_text[out++]='\n';
   while(*body&&*body!='>')++body;
   if(*body)++body;
   continue;
  }
  unsigned char c=*body++;
  if(hidden||c=='\r')continue;
  if(html&&(c==' '||c=='\t'||c=='\n')){
   if(out&&gui_browser_text[out-1]!=' '&&gui_browser_text[out-1]!='\n')
    gui_browser_text[out++]=' ';
  }else if(c=='\n'||c=='\t'||(c>=32&&c<127)){
   gui_browser_text[out++]=c=='\t'?' ':c;
  }else if(c>=192)gui_browser_text[out++]='?';
 }
 gui_browser_text[out]=0;
 gui_browser_status=complete?gui_browser_http_status:
                    used==sizeof(gui_browser_response)-1?"Limite de 16 KiB atingido.":
                    "Resposta HTTP incompleta.";
}

void gui_browser_draw(int x,int y,int w,int h)
{
 size_t columns=browser_columns(w),rows=browser_rows(h);
 int slash_x=x+w-GUI_BROWSER_SLASH_RIGHT;
 size_t address=w<100?7:(size_t)(w-62)/6;
 size_t offset=gui_browser_length>address?gui_browser_length-address:0;
 theme_fill(x+8,y+38,w-58,24,8,0xf1eef3,256);
 theme_outline(x+8,y+38,w-58,24,8,0xd5d1da,256);
 theme_fill(slash_x,y+GUI_BROWSER_SLASH_Y,
            GUI_BROWSER_SLASH_WIDTH,GUI_BROWSER_SLASH_HEIGHT,7,THEME_ACCENT,256);
 gui_char(slash_x+13,y+GUI_BROWSER_SLASH_Y+3,'/',0x00ffffff,2);
 if(browser_url_selected)theme_fill(x+9,y+42,(int)(gui_browser_length-offset)*6+2,14,0,THEME_SELECTION,256);
 gui_text(x+10,y+45,gui_browser_url+offset,0x002e242d,1);
 gui_text(x+10,y+66,gui_browser_status,0x002e242d,1);
 theme_text(x+10,y+h-22,"Enter abre   Setas rolam   Ctrl+C copia   Ctrl+V cola   Esc fecha",12,THEME_TEXT_MUTED);
 size_t row=0, col=0;
 size_t from=browser_anchor<browser_end?browser_anchor:browser_end,to=browser_anchor+browser_end-from;
 for(size_t i=0;gui_browser_text[i];++i){
  char c=gui_browser_text[i];
  browser_wrap(c,columns,&row,&col);
  if(row>=gui_browser_scroll+rows)break;
  if(row>=gui_browser_scroll){
   int px=x+10+(int)col*6,py=y+84+(int)(row-gui_browser_scroll)*10;
   if(i>=from&&i<to)theme_fill(px,py-1,c=='\n'?3:6,10,0,THEME_SELECTION,256);
   if(c!='\n')gui_char(px,py,c,0x002e242d,1);
  }
  browser_advance(c,&row,&col);
 }
}

void gui_browser_key(char key)
{
 if(key==1){ /* the page or, without one, the address */
  browser_anchor=browser_end=0;
  while(gui_browser_text[browser_end])++browser_end;
  browser_url_selected=!browser_end&&gui_browser_length;
  return;
 }
 if(key==12){browser_url_selected=gui_browser_length!=0;browser_anchor=browser_end=0;return;}
 if(key==3){browser_copy();return;}
 if(key==24){
  if(!browser_url_selected){browser_copy();return;}
  browser_copy();key='\b';
 }
 if(key==22&&!clipboard_length)return;
 if(browser_url_selected&&(key=='\b'||key==22||((uint8_t)key>=32&&(uint8_t)key<127))){
  gui_browser_url[gui_browser_length=0]=0;browser_url_selected=0;
  if(key=='\b')return;
 }
 if(key==22)browser_paste();
 else if(key=='\b'&&gui_browser_length)gui_browser_url[--gui_browser_length]=0;
 else if((uint8_t)key==0x80&&gui_browser_scroll)--gui_browser_scroll;
 else if((uint8_t)key==0x81){
  int x,y,w,h;gui_content_bounds(5,&x,&y,&w,&h);
  if(gui_browser_scroll+browser_rows(h)<=browser_last_row(browser_columns(w)))++gui_browser_scroll;
 }else if((uint8_t)key>=32&&(uint8_t)key<127&&
          gui_browser_length<sizeof(gui_browser_url)-1){
  gui_browser_url[gui_browser_length++]=key;
  gui_browser_url[gui_browser_length]=0;
 }
}
