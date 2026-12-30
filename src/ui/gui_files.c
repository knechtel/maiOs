/* Janelas de arquivos e do editor de texto. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "gui_clipboard.h"
#include "gui_config.h"
#include "scheduler.h"
#include "system.h"

int gui_editor_return_window=2;
ext4_entry_t gui_files_entries[GUI_FILES_CAPACITY];
char gui_files_path[512]="/";
int gui_files_count, gui_files_selected, gui_files_scroll;
static int gui_files_total, gui_files_error;

void gui_files_refresh(const char *destination){
 char previous[512];
 if(!disk_ready){gui_files_error=1;return;}
 scheduler_critical_enter();
 if(!ext4_pwd(previous,sizeof(previous))){gui_files_error=1;scheduler_critical_leave();return;}
 if(!ext4_chdir(gui_files_path)||!ext4_chdir(destination))gui_files_error=1;
 else if(!ext4_pwd(gui_files_path,sizeof(gui_files_path)))gui_files_error=1;
 else {
  int count=ext4_list(gui_files_entries,GUI_FILES_CAPACITY);
  gui_files_error=count<0;
  gui_files_total=count<0?0:count;
  gui_files_count=gui_files_total>GUI_FILES_CAPACITY?GUI_FILES_CAPACITY:gui_files_total;
  for(int i=1;i<gui_files_count;++i){ext4_entry_t item=gui_files_entries[i];int j=i;
   while(j>0&&item.directory&&!gui_files_entries[j-1].directory){gui_files_entries[j]=gui_files_entries[j-1];--j;}
   gui_files_entries[j]=item;
  }
  gui_files_selected=0;gui_files_scroll=0;
 }
 (void)ext4_chdir(previous);
 scheduler_critical_leave();
}

/* A narrow window leaves the sidebar out and moves the list to its place. */
int gui_files_sidebar(int w){return w>=330;}

/* Rows that fit in a window h units tall. */
int gui_files_rows(int h){int rows=(h-106)/27;return rows<1?1:rows;}

void gui_files_select(int delta){
 if(gui_files_count==0)return;
 gui_files_selected+=delta;
 if(gui_files_selected<0)gui_files_selected=0;
 if(gui_files_selected>=gui_files_count)gui_files_selected=gui_files_count-1;
}

void gui_files_open_selected(void){
 if(gui_files_count>0&&gui_files_entries[gui_files_selected].directory){
  char name[64];for(int i=0;i<64;++i)name[i]=gui_files_entries[gui_files_selected].name[i];
  gui_files_refresh(name);
 }
}

char gui_editor_text[GUI_EDITOR_CAPACITY], gui_editor_name[64];
static char gui_editor_path[512];
size_t gui_editor_length;
static size_t gui_editor_cursor, gui_editor_scroll;
/* The selection goes from here to the cursor. */
#define EDITOR_NO_ANCHOR ((size_t)-1)
static size_t gui_editor_anchor=EDITOR_NO_ANCHOR;
static int gui_editor_selecting; /* the mouse button is down */
int gui_editor_dirty, gui_editor_new, gui_editor_ask_close;
static int gui_editor_existing;

enum { EDITOR_CELL_W = 9, EDITOR_CELL_H = 18 }; /* like the terminal: whole glyphs fit */

static void gui_editor_bounds(int *x,int *y,int *w,int *h){gui_window_bounds(4,x,y,w,h);}
static int gui_editor_columns(void){int x,y,w,h;gui_editor_bounds(&x,&y,&w,&h);return w<45?1:(w-36)/EDITOR_CELL_W;}

const char *gui_editor_status;

static int gui_editor_rows(int h){int rows=(h-96)/EDITOR_CELL_H;return rows<1?1:rows;}

/* Moves a screen position past one character of the text. */
static void editor_step(char c,int columns,int *row,int *col){
 if(c=='\n'){++*row;*col=0;}
 else if(c!='\r'&&++*col>=columns){++*row;*col=0;}
}

static void editor_position(size_t offset,int *row,int *col){
 int columns=gui_editor_columns();
 *row=*col=0;
 for(size_t i=0;i<offset;++i)editor_step(gui_editor_text[i],columns,row,col);
}

/* Offset nearest to a column of a row, or missing if there is no such row. */
static size_t editor_offset(int target_row,int target_col,size_t missing){
 int columns=gui_editor_columns(),row=0,col=0,best_distance=1000;
 size_t best=missing;
 for(size_t i=0;row<=target_row;++i){
  if(row==target_row){int distance=col-target_col;if(distance<0)distance=-distance;if(distance<best_distance){best=i;best_distance=distance;}}
  if(i==gui_editor_length)break;
  editor_step(gui_editor_text[i],columns,&row,&col);
 }
 return best;
}

static int editor_selection(size_t *from,size_t *to){
 size_t anchor=gui_editor_anchor==EDITOR_NO_ANCHOR?gui_editor_cursor:gui_editor_anchor;
 *from=anchor<gui_editor_cursor?anchor:gui_editor_cursor;
 *to=anchor<gui_editor_cursor?gui_editor_cursor:anchor;
 return *from!=*to;
}

/* Puts a text in the place of the selection. Without room for all of it,
 * changes nothing. */
static void editor_replace(const char *text,size_t length){
 size_t from,to;
 (void)editor_selection(&from,&to);
 if(gui_editor_length-(to-from)+length>GUI_EDITOR_CAPACITY){gui_editor_status="LIMITE DE 8192 BYTES";return;}
 size_t tail=gui_editor_length-to;
 if(from+length<to)for(size_t i=0;i<tail;++i)gui_editor_text[from+length+i]=gui_editor_text[to+i];
 else for(size_t i=tail;i-->0;)gui_editor_text[from+length+i]=gui_editor_text[to+i];
 for(size_t i=0;i<length;++i)gui_editor_text[from+i]=text[i];
 gui_editor_length=from+length+tail;
 gui_editor_cursor=from+length;gui_editor_anchor=EDITOR_NO_ANCHOR;
 gui_editor_dirty=1;gui_editor_status="ALTERADO   CTRL S SALVA";
}

/* Offset under a point; above or below the text, one row beyond what is shown,
 * so that dragging there scrolls. */
static size_t editor_offset_at(int x,int y){
 int cx,cy,cw,ch;gui_content_bounds(4,&cx,&cy,&cw,&ch);
 int rows=gui_editor_rows(ch),row=y<cy+66?-1:(y-cy-66)/EDITOR_CELL_H;
 int col=(x-cx-18+EDITOR_CELL_W/2)/EDITOR_CELL_W;
 if(row>rows)row=rows;
 row+=(int)gui_editor_scroll;
 if(row<0)return 0;
 return editor_offset(row,col<0?0:col,gui_editor_length);
}

int gui_editor_select_start(int x,int y){
 int cx,cy,cw,ch;gui_content_bounds(4,&cx,&cy,&cw,&ch);
 if(gui_editor_new||y<cy+62||y>=cy+66+gui_editor_rows(ch)*EDITOR_CELL_H)return 0;
 size_t offset=editor_offset_at(x,y);
 if(!keyboard_shift_down())gui_editor_anchor=offset;
 else if(gui_editor_anchor==EDITOR_NO_ANCHOR)gui_editor_anchor=gui_editor_cursor;
 gui_editor_cursor=offset;gui_editor_selecting=1;
 return 1;
}

int gui_editor_select_update(int x,int y){
 if(!gui_editor_selecting)return 0;
 if(!(gui_mouse_buttons&1)){gui_editor_selecting=0;return 0;}
 size_t offset=editor_offset_at(x,y);
 if(offset==gui_editor_cursor)return 0;
 gui_editor_cursor=offset;
 return 1;
}

static int gui_editor_enter_directory(char previous[512]){
 return ext4_pwd(previous,512)&&ext4_chdir(gui_editor_path);
}

int gui_editor_open(int create,const char *path,const char *name){
 char previous[512];uint32_t size=0;uint8_t block[1024];int ok=1;
 for(int i=0;i<512;++i){gui_editor_path[i]=path[i];if(!path[i])break;}
 gui_editor_length=gui_editor_cursor=gui_editor_scroll=0;gui_editor_anchor=EDITOR_NO_ANCHOR;gui_editor_selecting=0;gui_editor_dirty=gui_editor_ask_close=0;gui_editor_new=create;gui_editor_existing=!create;
 gui_editor_status=create?"DIGITE O NOME E PRESSIONE ENTER":"CTRL S SALVA   ESC VOLTA";
 if(create){gui_editor_name[0]=0;return 1;}
 for(int i=0;i<64;++i){gui_editor_name[i]=name[i];if(!name[i])break;}
 scheduler_critical_enter();
 if(!gui_editor_enter_directory(previous)){scheduler_critical_leave();return 0;}
 if(ext4_entry_type(gui_editor_name)!=1||!ext4_read_start(gui_editor_name,&size))ok=0;
 else {
  if(size>GUI_EDITOR_CAPACITY)ok=0;
  for(uint32_t offset=0;ok&&offset<size;offset+=1024){
   if(!ext4_read_block(offset/1024,block)){ok=0;break;}
   uint32_t n=size-offset;if(n>1024)n=1024;
   for(uint32_t i=0;i<n;++i){uint8_t c=block[i];if(c==0||(c<32&&c!='\n'&&c!='\r'&&c!='\t')){ok=0;break;}gui_editor_text[offset+i]=(char)c;}
  }
  ext4_read_end();
 }
 (void)ext4_chdir(previous);scheduler_critical_leave();
 if(ok)gui_editor_length=size;
 return ok;
}

static void gui_editor_save(void){
 char previous[512];int ok=0;
 if(gui_editor_new){gui_editor_status="INFORME O NOME DO ARQUIVO";return;}
 scheduler_critical_enter();
 if(gui_editor_enter_directory(previous)){
  int type=ext4_entry_type(gui_editor_name);
  if((gui_editor_existing&&type==1)||(!gui_editor_existing&&type==0))
   ok=ext4_write(gui_editor_name,(const uint8_t*)gui_editor_text,gui_editor_length);
  (void)ext4_chdir(previous);
 }
 scheduler_critical_leave();
 if(ok&&streq(gui_editor_path,GUI_CONFIG_DIRECTORY)&&streq(gui_editor_name,GUI_CONFIG_NAME))gui_config_changed=1;
 if(ok){gui_editor_existing=1;gui_editor_dirty=0;gui_editor_ask_close=0;gui_editor_status="ARQUIVO SALVO";}
 else gui_editor_status="ERRO AO SALVAR";
}

int gui_editor_close(void){
 if(gui_editor_dirty&&!gui_editor_ask_close){gui_editor_ask_close=1;gui_editor_status="NAO SALVO: ESC NOVAMENTE DESCARTA";return 0;}
 gui_editor_ask_close=0;if(gui_editor_return_window==2)gui_files_refresh(".");return 1;
}

void gui_editor_draw(int x,int y,int w,int h){
 int columns=gui_editor_columns(),rows=gui_editor_rows(h);
 int label=theme_text(x+15,y+38,gui_editor_new?"Novo arquivo:":"Arquivo:",13,THEME_TEXT_MUTED);
 theme_text(x+21+label,y+38,gui_editor_name,13,THEME_TEXT);
 theme_fill(x+1,y+h-26,w-2,1,0,0xe0dce4,256);
 theme_text(x+15,y+h-22,gui_editor_status,12,THEME_TEXT_MUTED);
 if(gui_editor_new)return;
 int row=0,col=0,cursor_row=0,cursor_col=0;
 for(size_t i=0;i<=gui_editor_length;++i){
  if(i==gui_editor_cursor){cursor_row=row;cursor_col=col;}
  if(i==gui_editor_length)break;
  editor_step(gui_editor_text[i],columns,&row,&col);
 }
 if(cursor_row<(int)gui_editor_scroll)gui_editor_scroll=(size_t)cursor_row;
 if(cursor_row>=(int)gui_editor_scroll+rows)gui_editor_scroll=(size_t)(cursor_row-rows+1);
 size_t from,to;(void)editor_selection(&from,&to);
 row=col=0;
 for(size_t i=0;i<gui_editor_length;++i){unsigned char c=(unsigned char)gui_editor_text[i];
  /* A selected line break shows as half a cell. */
  if(i>=from&&i<to&&c!='\r'&&row>=(int)gui_editor_scroll&&row<(int)gui_editor_scroll+rows)
   theme_fill(x+18+col*EDITOR_CELL_W,y+66+(row-(int)gui_editor_scroll)*EDITOR_CELL_H,c=='\n'?EDITOR_CELL_W/2:EDITOR_CELL_W,EDITOR_CELL_H,0,THEME_SELECTION,256);
  if(c=='\n'){++row;col=0;continue;}if(c=='\r')continue;
  if(row>=(int)gui_editor_scroll&&row<(int)gui_editor_scroll+rows)theme_mono_char(x+18+col*EDITOR_CELL_W,y+66+(row-(int)gui_editor_scroll)*EDITOR_CELL_H,(c>=32&&c<127)?c:'?',EDITOR_CELL_W,EDITOR_CELL_H,0x263d66);
  if(++col>=columns){++row;col=0;}
 }
 theme_fill(x+18+cursor_col*EDITOR_CELL_W,y+66+(cursor_row-(int)gui_editor_scroll)*EDITOR_CELL_H,2,17,1,THEME_ACCENT,256);
}

void gui_editor_key(char key){
 if(gui_editor_new){size_t n=0;while(gui_editor_name[n])++n;
  if(key==22){
   size_t offset=0;int c;
   while((c=clipboard_next(&offset))>=32&&n<63)if(c<127&&c!='/')gui_editor_name[n++]=(char)c;
   gui_editor_name[n]=0;
   return;
  }
  if(key=='\b'&&n)gui_editor_name[n-1]=0;
  else if(key=='\n'&&n&&!streq(gui_editor_name,".")&&!streq(gui_editor_name,"..")){
   char previous[512];int exists=1;scheduler_critical_enter();
   if(gui_editor_enter_directory(previous)){exists=ext4_entry_type(gui_editor_name);(void)ext4_chdir(previous);}scheduler_critical_leave();
   if(exists)gui_editor_status="NOME JA EXISTE OU DISCO INDISPONIVEL";
   else {gui_editor_new=0;gui_editor_dirty=1;gui_editor_status="CTRL S SALVA   ESC VOLTA";}
  }else if((uint8_t)key>=32&&(uint8_t)key<127&&key!='/'&&n<63){gui_editor_name[n]=key;gui_editor_name[n+1]=0;}
  return;
 }
 gui_editor_ask_close=0;
 if(key==19){gui_editor_save();return;}
 if(key==1){gui_editor_anchor=0;gui_editor_cursor=gui_editor_length;return;}
 if(key==3||key==24){
  size_t from,to;
  if(!editor_selection(&from,&to)){gui_editor_status="NADA SELECIONADO";return;}
  clipboard_set(gui_editor_text+from,to-from);
  gui_editor_status="COPIADO   CTRL V COLA";
  if(key==3)return;
  editor_replace(0,0);
  return;
 }
 if(key==22){if(clipboard_length)editor_replace(clipboard_text,clipboard_length);return;}
 if((uint8_t)key>=0x80&&(uint8_t)key<=0x83){
  size_t from,to;
  int selected=editor_selection(&from,&to);
  if(!keyboard_shift_down()){
   gui_editor_anchor=EDITOR_NO_ANCHOR;
   if(selected&&(uint8_t)key>=0x82){gui_editor_cursor=(uint8_t)key==0x82?from:to;return;}
  }else if(gui_editor_anchor==EDITOR_NO_ANCHOR)gui_editor_anchor=gui_editor_cursor;
  if((uint8_t)key==0x82){if(gui_editor_cursor)--gui_editor_cursor;}
  else if((uint8_t)key==0x83){if(gui_editor_cursor<gui_editor_length)++gui_editor_cursor;}
  else{
   int row,col;editor_position(gui_editor_cursor,&row,&col);
   row+=(uint8_t)key==0x80?-1:1;
   if(row>=0)gui_editor_cursor=editor_offset(row,col,gui_editor_cursor);
  }
  return;
 }
 if(key=='\b'||(uint8_t)key==0x86){
  size_t from,to;
  if(!editor_selection(&from,&to)){
   if(key=='\b'?!gui_editor_cursor:gui_editor_cursor==gui_editor_length)return;
   gui_editor_anchor=key=='\b'?gui_editor_cursor-1:gui_editor_cursor+1;
  }
  editor_replace(0,0);
 }else if(key=='\n'||((uint8_t)key>=32&&(uint8_t)key<127))editor_replace(&key,1);
}

/* Text of an editor buffer that does not come from a file on disk yet. */
void gui_editor_fill(const char *text){
 gui_editor_length=0;
 while(text[gui_editor_length]&&gui_editor_length<GUI_EDITOR_CAPACITY){gui_editor_text[gui_editor_length]=text[gui_editor_length];++gui_editor_length;}
}

void gui_files_draw(int x,int y,int w,int h,int header){
 int rows=gui_files_rows(h);
 if(gui_files_selected<gui_files_scroll)gui_files_scroll=gui_files_selected;
 if(gui_files_selected>=gui_files_scroll+rows)gui_files_scroll=gui_files_selected-rows+1;
 int sidebar=gui_files_sidebar(w);
 if(!sidebar){x-=GUI_FILES_SIDEBAR;w+=GUI_FILES_SIDEBAR;goto list;}
 /* Sidebar (hit boxes: Inicio y+62..93, Voltar y+93..123, x+4..129). */
 theme_fill(x+1,y+33,128,h-34,gui_config.rounding,THEME_WINDOW_ALT,256);
 theme_fill(x+30,y+33,99,h-34,0,THEME_WINDOW_ALT,256);
 if(header)theme_fill(x+1,y+33,40,30,0,THEME_WINDOW_ALT,256);
 theme_fill(x+129,y+33,1,h-34,0,0xdcd8e0,256);
 theme_text(x+16,y+40,"Locais",12,THEME_TEXT_MUTED);
 theme_fill(x+8,y+63,116,28,8,0xe3dfe7,256);
 theme_icon(THEME_ICON_HOME,x+14,y+67,20);
 theme_text(x+40,y+68,"In\355cio",14,THEME_TEXT);
 theme_icon(THEME_ICON_BACK,x+14,y+97,20);
 theme_text(x+40,y+98,"Voltar",14,THEME_TEXT);
 const char *hints[]={"Setas navegam","Enter abre","Backspace volta","F4 novo texto"};
 for(int i=0;i<4;++i)theme_text(x+16,y+150+i*20,hints[i],12,THEME_TEXT_MUTED);
list:
 /* Location bar. */
 theme_fill(x+138,y+38,w-150,26,8,0xffffff,256);
 theme_outline(x+138,y+38,w-150,26,8,0xd5d1da,256);
 theme_icon(THEME_ICON_FOLDER,x+144,y+41,20);
 char path[160];int n=0;while(gui_files_path[n]&&n<159){path[n]=gui_files_path[n];++n;}path[n]=0;
 theme_text(x+170,y+42,path,14,THEME_TEXT);
 if(gui_files_error){theme_text(x+145,y+84,"Disco ou pasta indispon\355vel",14,THEME_DANGER);return;}
 if(!gui_files_count)theme_text(x+145,y+84,"Pasta vazia",14,THEME_TEXT_MUTED);
 for(int row=0;row<rows;++row){int index=gui_files_scroll+row;if(index>=gui_files_count)break;
  int ry=y+70+row*27;
  if(index==gui_files_selected)theme_fill(x+135,ry,w-148,25,7,THEME_SELECTION,256);
  theme_icon(gui_files_entries[index].directory?THEME_ICON_FOLDER:THEME_ICON_FILE,x+143,ry+2,21);
  char name[160];int j=0;while(gui_files_entries[index].name[j]&&j<159){name[j]=gui_files_entries[index].name[j];++j;}name[j]=0;
  theme_text(x+172,ry+3,name,14,THEME_TEXT);
 }
 if(gui_files_total>GUI_FILES_CAPACITY)theme_text(x+140,y+h-36,"Lista limitada a 128 itens",12,THEME_DANGER);
}
