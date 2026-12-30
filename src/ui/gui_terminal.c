/* Janelas de terminal do desktop: cada uma com tela, histórico e diretório. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "gui_clipboard.h"
#include "gui_tiling.h"
#include "scheduler.h"
#include "system.h"

uint8_t gui_terminal_active;

/* Each terminal window has its own screen, cursor, command line and working
 * directory. Only one of them lives in the console globals (term_shadow,
 * cursor_x...) at a time: the others wait here until they get the focus. */
const int gui_terminal_ids[GUI_TERMINALS] = {1, 8, 9, 10, 11, 12, 13, 14, 15, 16};
gui_terminal_t gui_terminals[GUI_TERMINALS];
int gui_terminal_current = -1; /* slot whose state is in the globals */
char gui_command[INPUT_SIZE];
size_t gui_command_length;
char gui_history[GUI_HISTORY][INPUT_SIZE];
size_t gui_history_count, gui_history_position;

int gui_terminal_slot(int window)
{
 for (int i = 0; i < GUI_TERMINALS; ++i) if (gui_terminal_ids[i] == window) return i;
 return -1;
}

int gui_is_terminal(int window) { return gui_terminal_slot(window) >= 0; }

int gui_terminal_window(void)
{
 return gui_terminal_current >= 0 ? gui_terminal_ids[gui_terminal_current] : 1;
}

/* The terminal repaints changed cells straight to the screen, which is only
 * right when no window in front of it covers them. */
int gui_terminal_drawable(void)
{
 if(gui_terminal_painting)return 1;
 int order[GUI_WINDOWS],count=gui_draw_order(order),i=0;
 while(i<count&&order[i]!=gui_terminal_window())++i;
 if(i==count)return 0;
 int tx,ty,tw,th;gui_terminal_bounds(&tx,&ty,&tw,&th);
 for(++i;i<count;++i){
  int wx,wy,ww,wh;gui_window_bounds(order[i],&wx,&wy,&ww,&wh);
  if(gui_rects_overlap(tx,ty,tw,th,wx,wy,ww,wh))return 0;
 }
 return 1;
}

const uint32_t gui_terminal_background=0x00300a24;
static const uint32_t gui_terminal_foreground=0x00f7f2f5;

/* The terminal window shows the console grid (VGA_MEMORY) cell by cell.
 * term_shown remembers what is on screen, so only changed cells are drawn. */
enum { TERM_CELL_W = 9, TERM_CELL_H = 18 }; /* logical units */

static uint32_t term_shown[TERM_MAX_COLS * TERM_MAX_ROWS];
static int term_view_x = -1, term_view_y, term_view_cols, term_view_cell;
uint8_t gui_terminal_started;
static const uint32_t term_palette[16] = {
 0x4a4452, 0xe5574b, 0x6fbf4a, 0xe8b93a, 0x5a8fe0, 0xb16fd6, 0x3fb8c4, 0xd3d0d8,
 0x8a8494, 0xff7b6e, 0x9ae070, 0xffd866, 0x84b4ff, 0xd59bf5, 0x6fe0ea, 0xf7f2f5
};

static void select_clear(void);

/* Text area of the terminal window in physical pixels, and the cell size. */
static void gui_terminal_area_of(int window,int *x,int *y,int *w,int *h,int *cw,int *ch){
 int wx,wy,ww,wh; gui_window_bounds(window,&wx,&wy,&ww,&wh);
 gui_theme();
 int top=gui_window_header(window)?40:10,side=gui_window_header(window)?16:12;
 *x=gui_scaled(wx+side);*y=gui_scaled(wy+top);
 *w=gui_scaled(wx+ww-side)-*x;*h=gui_scaled(wy+wh-(top>10?12:8))-*y;
 if(*w<0)*w=0;
 if(*h<0)*h=0;
 *cw=gui_scaled(TERM_CELL_W);*ch=gui_scaled(TERM_CELL_H);
 if(*cw<6)*cw=6;
 if(*ch<12)*ch=12;
}

static void gui_terminal_area(int *x,int *y,int *w,int *h,int *cw,int *ch){
 gui_terminal_area_of(gui_terminal_window(),x,y,w,h,cw,ch);
}

/* Grid that fits the window. */
static void term_grid(int window,size_t *cols,size_t *rows){
 int x,y,w,h,cw,ch; gui_terminal_area_of(window,&x,&y,&w,&h,&cw,&ch);
 *cols=(size_t)(w/cw);*rows=(size_t)(h/ch);
 if(*cols<20)*cols=20;
 if(*rows<5)*rows=5;
 if(*cols>TERM_MAX_COLS)*cols=TERM_MAX_COLS;
 if(*rows>TERM_MAX_ROWS)*rows=TERM_MAX_ROWS;
}

/* Resizes a grid in place, rewrapping its text. */
static void term_resize(uint16_t *cells,size_t *old_cols,size_t *old_rows,size_t cols,size_t rows,size_t *x,size_t *y){
 static uint16_t previous[TERM_MAX_COLS*TERM_MAX_ROWS];
 for(size_t i=0;i<*old_cols**old_rows;++i)previous[i]=cells[i];
 term_reflow(previous,*old_cols,*old_rows,cells,cols,rows,(uint16_t)((VGA_COLOR<<8)|' '),x,y);
 *old_cols=cols;*old_rows=rows;
}

void gui_terminal_sync_size(void){
 if(linux_process_active||gui_resizing||term_cells!=term_shadow||linux_alt_screen_active)return;
 size_t cols,rows; term_grid(gui_terminal_window(),&cols,&rows);
 if(cols==term_cols&&rows==term_rows)return;
 select_clear();
 term_resize(term_shadow,&term_cols,&term_rows,cols,rows,&cursor_x,&cursor_y);
 saved_cursor_x=saved_cursor_y=0;
 ansi_scroll_top=0;ansi_scroll_bottom=rows-1;
 term_view_x=-1;
}

/* The same for a terminal that is not the live one. */
static void gui_terminal_sync_saved(int window){
 gui_terminal_t *t=&gui_terminals[gui_terminal_slot(window)];
 size_t cols,rows; term_grid(window,&cols,&rows);
 if(gui_resizing||(cols==t->cols&&rows==t->rows))return;
 term_resize(t->cells,&t->cols,&t->rows,cols,rows,&t->cursor_x,&t->cursor_y);
 t->saved_x=t->saved_y=0;
 t->scroll_top=0;t->scroll_bottom=rows-1;
}

/* Selected cells of the live terminal, from the one where the button went down
 * to the one under the pointer. The sum of their text tells when the program
 * writes over them, which ends the selection. */
static int select_active, select_dragging;
static size_t select_anchor, select_end;
static uint32_t select_sum;

static size_t select_first(void){return select_anchor<select_end?select_anchor:select_end;}
static size_t select_last(void){return select_anchor<select_end?select_end:select_anchor;}

static uint32_t select_checksum(void){
 uint32_t sum=2166136261u;
 for(size_t i=select_first();i<=select_last();++i)sum=(sum^(uint8_t)term_shadow[i])*16777619u;
 return sum;
}

static int select_valid(void){
 if(select_active&&(select_last()>=term_cols*term_rows||select_checksum()!=select_sum))select_active=0;
 return select_active;
}

static void select_clear(void){select_active=select_dragging=0;}

/* Cell under the pointer; outside the text, the nearest one. */
static size_t select_cell(int *inside){
 int x,y,w,h,cw,ch; gui_terminal_area(&x,&y,&w,&h,&cw,&ch);
 int col=(gui_mouse_x-x)/cw,row=(gui_mouse_y-y)/ch;
 *inside=gui_mouse_x>=x&&gui_mouse_y>=y&&gui_mouse_x<x+w&&gui_mouse_y<y+h;
 if(gui_mouse_y<y)col=row=0;
 if(col<0)col=0;
 if(col>=(int)term_cols)col=(int)term_cols-1;
 if(row>=(int)term_rows){row=(int)term_rows-1;col=(int)term_cols-1;}
 return (size_t)row*term_cols+(size_t)col;
}

int gui_terminal_select_start(void){
 int inside;size_t cell=select_cell(&inside);
 select_clear();
 if(!inside||term_cells!=term_shadow)return 0;
 select_anchor=select_end=cell;select_dragging=1;
 return 1;
}

/* A click alone selects nothing: the pointer has to reach another cell. */
int gui_terminal_select_update(void){
 if(!select_dragging)return 0;
 if(!(gui_mouse_buttons&1)){select_dragging=0;return 0;}
 int inside;size_t cell=select_cell(&inside);
 if(cell==select_end)return 0;
 select_end=cell;select_active=1;select_sum=select_checksum();
 return 1;
}

void gui_terminal_pointer(void){
 static int x,y,buttons;
 if(!gui_desktop_active||gui_netsurf_active)return;
 int pressed=(gui_mouse_buttons&1)&&!(buttons&1);
 buttons=gui_mouse_buttons;
 if(gui_terminal_drawable()&&((pressed&&gui_terminal_select_start())||gui_terminal_select_update()))gui_terminal_flush(0);
 if(x==gui_mouse_x&&y==gui_mouse_y)return;
 x=gui_mouse_x;y=gui_mouse_y;
 gui_cursor_restore();gui_cursor_draw();
}

void gui_terminal_copy(void){
 if(select_valid())clipboard_set_cells(term_shadow,term_cols,select_first(),select_last());
}

/* The command line is a single one: line breaks become spaces, and nothing
 * runs before Enter. */
void gui_terminal_paste(void){
 size_t offset=0;int c,gap=0;
 ++term_defer_flush;
 while((c=clipboard_next(&offset))>=0){
  if(c=='\n'||c=='\t'){gap=1;continue;}
  if(gap&&gui_command_length&&gui_command_length<sizeof(gui_command)-1){gui_command[gui_command_length++]=' ';put_char(' ');}
  gap=0;
  if(gui_command_length>=sizeof(gui_command)-1)break;
  if(c>=0x7f)c='?'; /* the shell only takes ASCII */
  gui_command[gui_command_length++]=(char)c;put_char((char)c);
 }
 --term_defer_flush;
 gui_terminal_flush(0);
}

static void term_fill(int x,int y,int w,int h,uint32_t c){
 if(x<0){w+=x;x=0;}
 if(y<0){h+=y;y=0;}
 if(x+w>(int)gui_width)w=(int)gui_width-x;
 if(y+h>(int)gui_height)h=(int)gui_height-y;
 for(int j=0;j<h;++j){
  volatile uint32_t *row=(volatile uint32_t*)((uintptr_t)gui_fb+(uint32_t)(y+j)*gui_pitch)+x;
  for(int i=0;i<w;++i)row[i]=c;
 }
}

static void term_draw_cell(int px,int py,int cw,int ch,uint32_t value){
 uint8_t attribute=(uint8_t)(value>>8),glyph=(uint8_t)value;
 uint8_t fg=attribute&15,bg=attribute>>4;
 uint32_t background=bg?term_palette[bg]:gui_terminal_background;
 uint32_t foreground=fg?term_palette[fg]:bg?gui_terminal_background:term_palette[0];
 if(fg==15)foreground=gui_terminal_foreground;
 if(value&0x20000u){background=0xf6d3c3;foreground=0x300a24;}
 if(value&0x10000u){uint32_t swap=background;background=foreground;foreground=swap;}
 term_fill(px,py,cw,ch,background);
 if(glyph>' ')theme_mono_char_px(px,py,glyph,cw,ch,foreground);
}

/* Draws the cells that changed since the last call (all of them when forced). */
void gui_terminal_flush(int force){
 if(!gui_fb||!gui_desktop_active||!gui_terminal_drawable()||gui_netsurf_active||term_defer_flush)return;
 if(term_cells!=term_shadow)return;
 int x,y,w,h,cw,ch; gui_terminal_area(&x,&y,&w,&h,&cw,&ch);
 if(x!=term_view_x||y!=term_view_y||(int)term_cols!=term_view_cols||cw!=term_view_cell){
  force=1;term_view_x=x;term_view_y=y;term_view_cols=(int)term_cols;term_view_cell=cw;
 }
 size_t cursor=gui_terminal_active&&ansi_cursor_visible&&cursor_x<term_cols&&cursor_y<term_rows?cursor_y*term_cols+cursor_x:(size_t)-1;
 int pointer_hidden=0,selected=select_valid();
 size_t first=selected?select_first():1,last=selected?select_last():0;
 for(size_t row=0;row<term_rows;++row){
  int py=y+(int)row*ch;
  if(py+ch>y+h)break;
  for(size_t col=0;col<term_cols;++col){
   int px=x+(int)col*cw;
   if(px+cw>x+w)break;
   size_t i=row*term_cols+col;
   uint32_t value=term_shadow[i]|(i==cursor?0x10000u:0u)|(i>=first&&i<=last?0x20000u:0u);
   if(!force&&term_shown[i]==value)continue;
   /* gui_draw draws the pointer itself once the whole frame is painted. */
   if(!pointer_hidden&&!gui_terminal_painting){gui_cursor_restore();pointer_hidden=1;}
   term_draw_cell(px,py,cw,ch,value);
   term_shown[i]=value;
  }
 }
 if(pointer_hidden)gui_cursor_draw();
}

void gui_console_char(char c){put_char(c);}

void gui_terminal_prompt(void){
 gui_terminal_started=1;
 print("MAIOS:/# ");
}

/* Guarda o comando digitado (sem repetir o último) e volta ao fim do histórico. */
void gui_history_add(void){
 if(gui_command_length&&(!gui_history_count||!streq(gui_command,gui_history[(gui_history_count-1)%GUI_HISTORY]))){
  char *slot=gui_history[gui_history_count%GUI_HISTORY];
  for(size_t i=0;i<=gui_command_length;++i)slot[i]=gui_command[i];
  ++gui_history_count;
 }
 gui_history_position=gui_history_count;
}

/* Troca a linha digitada pelo comando anterior (-1) ou seguinte (+1). */
void gui_history_move(int direction){
 size_t oldest=gui_history_count>GUI_HISTORY?gui_history_count-GUI_HISTORY:0;
 if(direction<0){if(gui_history_position<=oldest)return;--gui_history_position;}
 else{if(gui_history_position>=gui_history_count)return;++gui_history_position;}
 while(gui_command_length){--gui_command_length;put_char('\b');}
 if(gui_history_position==gui_history_count)return;
 const char *entry=gui_history[gui_history_position%GUI_HISTORY];
 while(entry[gui_command_length]&&gui_command_length<sizeof(gui_command)-1){
  gui_command[gui_command_length]=entry[gui_command_length];put_char(entry[gui_command_length]);++gui_command_length;
 }
}

/* First time the window opens: empty screen and a prompt. */
void gui_terminal_begin(void){
 if(gui_terminal_started)return;
 ansi_reset_attributes();clear_screen();gui_terminal_sync_size();
 gui_terminal_prompt();
}

void gui_terminal_close(void){
 select_clear();
 gui_terminal_started=0;clear_screen();gui_command_length=0;
 if(gui_terminal_current>=0)gui_terminals[gui_terminal_current].open=0;
}

/* Moves the live console state into the current terminal's slot. */
static void gui_terminal_save(void){
 if(gui_terminal_current<0||term_cells!=term_shadow)return;
 gui_terminal_t *t=&gui_terminals[gui_terminal_current];
 t->cols=term_cols;t->rows=term_rows;
 for(size_t i=0;i<term_cols*term_rows;++i)t->cells[i]=term_shadow[i];
 t->cursor_x=cursor_x;t->cursor_y=cursor_y;t->saved_x=saved_cursor_x;t->saved_y=saved_cursor_y;
 t->scroll_top=ansi_scroll_top;t->scroll_bottom=ansi_scroll_bottom;
 t->color=color;t->sgr_fg=sgr_fg;t->sgr_bg=sgr_bg;t->sgr_bold=sgr_bold;t->sgr_reverse=sgr_reverse;
 t->cursor_visible=ansi_cursor_visible;t->started=gui_terminal_started;
 t->command_length=gui_command_length;
 for(size_t i=0;i<gui_command_length;++i)t->command[i]=gui_command[i];
 t->cwd[0]=0;
 if(disk_ready){scheduler_critical_enter();if(!ext4_pwd(t->cwd,sizeof(t->cwd)))t->cwd[0]=0;scheduler_critical_leave();}
}

/* Makes another terminal the live one. */
void gui_terminal_switch(int slot){
 if(slot<0||slot==gui_terminal_current||term_cells!=term_shadow||linux_alt_screen_active)return;
 gui_terminal_save();
 select_clear();
 gui_terminal_t *t=&gui_terminals[slot];
 gui_terminal_current=slot;
 term_view_x=-1;
 if(!t->started){
  /* A new terminal: gui_terminal_begin clears it; it keeps the directory. */
  gui_terminal_started=0;gui_command_length=0;
  return;
 }
 term_cols=t->cols;term_rows=t->rows;
 for(size_t i=0;i<term_cols*term_rows;++i)term_shadow[i]=t->cells[i];
 cursor_x=t->cursor_x;cursor_y=t->cursor_y;saved_cursor_x=t->saved_x;saved_cursor_y=t->saved_y;
 ansi_scroll_top=t->scroll_top;ansi_scroll_bottom=t->scroll_bottom;
 color=t->color;sgr_fg=t->sgr_fg;sgr_bg=t->sgr_bg;sgr_bold=t->sgr_bold;sgr_reverse=t->sgr_reverse;
 ansi_cursor_visible=t->cursor_visible;gui_terminal_started=1;
 gui_command_length=t->command_length;
 for(size_t i=0;i<gui_command_length;++i)gui_command[i]=t->command[i];
 if(disk_ready&&t->cwd[0]){scheduler_critical_enter();(void)ext4_chdir(t->cwd);scheduler_critical_leave();}
}

/* Paints a terminal that is not the live one from its saved cells. */
void gui_terminal_paint_saved(int window){
 int slot=gui_terminal_slot(window);
 if(slot<0)return;
 gui_terminal_t *t=&gui_terminals[slot];
 if(!t->started)return;
 gui_terminal_sync_saved(window);
 int x,y,w,h,cw,ch; gui_terminal_area_of(window,&x,&y,&w,&h,&cw,&ch);
 for(size_t row=0;row<t->rows;++row){
  int py=y+(int)row*ch;
  if(py+ch>y+h)break;
  for(size_t col=0;col<t->cols;++col){
   int px=x+(int)col*cw;
   if(px+cw>x+w)break;
   term_draw_cell(px,py,cw,ch,t->cells[row*t->cols+col]);
  }
 }
}
