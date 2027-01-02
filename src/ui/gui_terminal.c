/* Janelas de terminal do desktop: cada uma com tela, histórico e diretório. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "gui_clipboard.h"
#include "gui_tiling.h"
#include "scheduler.h"
#include "terminal_auth.h"
#include "system.h"

uint8_t gui_terminal_active;

/* Each terminal window has its own console: screen, command line, working
 * directory and Linux program. The shell uses the one with the focus. */
const int gui_terminal_ids[GUI_TERMINALS] = {1, 8, 9, 10, 11, 12, 13, 14, 15, 16};
int gui_terminal_current = -1; /* the last one to have the focus */
char gui_history[GUI_HISTORY][INPUT_SIZE];
size_t gui_history_count, gui_history_position;

int gui_terminal_slot(int window)
{
 for (int i = 0; i < GUI_TERMINALS; ++i) if (gui_terminal_ids[i] == window) return i;
 return -1;
}

int gui_is_terminal(int window) { return gui_terminal_slot(window) >= 0; }

console_t *gui_terminal_console(int slot) { return &consoles[slot + 1]; }

int gui_terminal_window(void)
{
 return gui_terminal_current >= 0 ? gui_terminal_ids[gui_terminal_current] : 1;
}

/* Changed cells go straight to the screen, which is only right when nothing in
 * front of the window covers it. overlays: also the menu and the dock. */
int gui_window_uncovered(int window,int overlays)
{
 int order[GUI_WINDOWS],count=gui_draw_order(order),i=0;
 while(i<count&&order[i]!=window)++i;
 if(i==count)return 0;
 int tx,ty,tw,th;gui_window_bounds(window,&tx,&ty,&tw,&th);
 if(overlays&&(gui_menu_shown||(gui_dock_visible()&&ty+th>gui_ui_height-GUI_DOCK_RESERVE)))return 0;
 for(++i;i<count;++i){
  int wx,wy,ww,wh;gui_window_bounds(order[i],&wx,&wy,&ww,&wh);
  if(gui_rects_overlap(tx,ty,tw,th,wx,wy,ww,wh))return 0;
 }
 return 1;
}

const uint32_t gui_terminal_background=0x00300a24;
static const uint32_t gui_terminal_foreground=0x00f7f2f5;

/* A terminal window shows its grid cell by cell. term_shown remembers what is on
 * screen, so only changed cells are drawn. */
enum { TERM_CELL_W = 9, TERM_CELL_H = 18 }; /* logical units */

static struct {
 int x, y, cols, cell;
 uint32_t shown[TERM_MAX_COLS * TERM_MAX_ROWS];
} term_views[GUI_TERMINALS];
static const uint32_t term_palette[16] = {
 0x4a4452, 0xe5574b, 0x6fbf4a, 0xe8b93a, 0x5a8fe0, 0xb16fd6, 0x3fb8c4, 0xd3d0d8,
 0x8a8494, 0xff7b6e, 0x9ae070, 0xffd866, 0x84b4ff, 0xd59bf5, 0x6fe0ea, 0xf7f2f5
};

/* Selected cells of a terminal, from the one where the button went down
 * to the one under the pointer. The sum of their text tells when the program
 * writes over them, which ends the selection. */
static int select_active, select_dragging, select_slot;
static size_t select_anchor, select_end;
static uint32_t select_sum;

static size_t select_first(void){return select_anchor<select_end?select_anchor:select_end;}
static size_t select_last(void){return select_anchor<select_end?select_end:select_anchor;}

static void select_clear(void){select_active=select_dragging=0;}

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
static void term_resize(uint16_t *cells,size_t old_cols,size_t old_rows,size_t cols,size_t rows,size_t *x,size_t *y){
 static uint16_t previous[TERM_MAX_COLS*TERM_MAX_ROWS];
 for(size_t i=0;i<old_cols*old_rows;++i)previous[i]=cells[i];
 term_reflow(previous,old_cols,old_rows,cells,cols,rows,(uint16_t)((VGA_COLOR<<8)|' '),x,y);
}

/* Fits the grid to the window and tells the program in it. */
static void gui_terminal_sync_size(int slot){
 console_t *t=gui_terminal_console(slot);
 size_t cols,rows; term_grid(gui_terminal_ids[slot],&cols,&rows);
 if(gui_resizing||(cols==t->cols&&rows==t->rows))return;
 if(slot==select_slot)select_clear();
 console_enter();
 term_resize(t->shadow,t->cols,t->rows,cols,rows,&t->x,&t->y);
 if(t->alt_screen){
  term_resize(t->primary.cells,t->cols,t->rows,cols,rows,&t->primary.x,&t->primary.y);
  t->primary.top=0;t->primary.bottom=rows-1;
 }
 t->cols=cols;t->rows=rows;
 t->saved_x=t->saved_y=0;t->wrap_pending=0;
 t->scroll_top=0;t->scroll_bottom=rows-1;
 linux_console_resized((unsigned int)slot+1u);
 console_leave();
 term_views[slot].cols=0;
}

static uint32_t select_checksum(void){
 uint32_t sum=2166136261u;
 const uint16_t *cells=gui_terminal_console(select_slot)->shadow;
 for(size_t i=select_first();i<=select_last();++i)sum=(sum^(uint8_t)cells[i])*16777619u;
 return sum;
}

static int select_valid(void){
 const console_t *t=gui_terminal_console(select_slot);
 if(select_active&&(select_last()>=t->cols*t->rows||select_checksum()!=select_sum))select_active=0;
 return select_active;
}

/* Cell under the pointer; outside the text, the nearest one. */
static size_t select_cell(int *inside){
 const console_t *t=gui_terminal_console(select_slot);
 int x,y,w,h,cw,ch; gui_terminal_area_of(gui_terminal_ids[select_slot],&x,&y,&w,&h,&cw,&ch);
 int col=(gui_mouse_x-x)/cw,row=(gui_mouse_y-y)/ch;
 *inside=gui_mouse_x>=x&&gui_mouse_y>=y&&gui_mouse_x<x+w&&gui_mouse_y<y+h;
 if(gui_mouse_y<y)col=row=0;
 if(col<0)col=0;
 if(col>=(int)t->cols)col=(int)t->cols-1;
 if(row>=(int)t->rows){row=(int)t->rows-1;col=(int)t->cols-1;}
 return (size_t)row*t->cols+(size_t)col;
}

int gui_terminal_select_start(void){
 if(gui_terminal_current<0)return 0;
 if(select_active)gui_terminal_console(select_slot)->dirty=1;
 select_clear();
 select_slot=gui_terminal_current;
 int inside;size_t cell=select_cell(&inside);
 if(!inside)return 0;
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
 gui_terminal_console(select_slot)->dirty=1;
 return 1;
}

void gui_terminal_copy(void){
 if(select_valid())clipboard_set_cells(gui_terminal_console(select_slot)->shadow,gui_terminal_console(select_slot)->cols,select_first(),select_last());
}

/* The command line is a single one: line breaks become spaces, and nothing
 * runs before Enter. */
void gui_terminal_paste(void){
 size_t offset=0;int c,gap=0;
 ++term_defer_flush;
 while((c=clipboard_next(&offset))>=0){
  if(c=='\n'||c=='\t'){gap=1;continue;}
  if(gap&&console->command_length&&console->command_length<sizeof(console->command)-1){console->command[console->command_length++]=' ';put_char(' ');}
  gap=0;
  if(console->command_length>=sizeof(console->command)-1)break;
  if(c>=0x7f)c='?'; /* the shell only takes ASCII */
  console->command[console->command_length++]=(char)c;put_char((char)c);
 }
 --term_defer_flush;
 gui_terminal_flush();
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
static void term_draw(int slot,int force){
 console_t *t=gui_terminal_console(slot);
 int x,y,w,h,cw,ch; gui_terminal_area_of(gui_terminal_ids[slot],&x,&y,&w,&h,&cw,&ch);
 if(x!=term_views[slot].x||y!=term_views[slot].y||(int)t->cols!=term_views[slot].cols||cw!=term_views[slot].cell){
  force=1;term_views[slot].x=x;term_views[slot].y=y;term_views[slot].cols=(int)t->cols;term_views[slot].cell=cw;
 }
 t->dirty=0;
 int focused=gui_terminal_active&&slot==gui_terminal_current;
 size_t cursor=focused&&t->cursor_visible&&t->x<t->cols&&t->y<t->rows?t->y*t->cols+t->x:(size_t)-1;
 int pointer_hidden=0,selected=slot==select_slot&&select_valid();
 size_t first=selected?select_first():1,last=selected?select_last():0;
 for(size_t row=0;row<t->rows;++row){
  int py=y+(int)row*ch;
  if(py+ch>y+h)break;
  for(size_t col=0;col<t->cols;++col){
   int px=x+(int)col*cw;
   if(px+cw>x+w)break;
   size_t i=row*t->cols+col;
   uint32_t value=t->shadow[i]|(i==cursor?0x10000u:0u)|(i>=first&&i<=last?0x20000u:0u);
   if(!force&&term_views[slot].shown[i]==value)continue;
   /* gui_draw draws the pointer itself once the whole frame is painted. */
   if(!pointer_hidden&&!gui_terminal_painting){gui_cursor_restore();pointer_hidden=1;}
   term_draw_cell(px,py,cw,ch,value);
   term_views[slot].shown[i]=value;
  }
 }
 if(pointer_hidden)gui_cursor_draw();
}

/* What the shell just printed, without waiting for the desktop's next round. */
void gui_terminal_flush(void){
 if(!gui_fb||!gui_desktop_active||term_defer_flush||task_current_id()!=0||console==&consoles[0])return;
 int slot=(int)(console-consoles)-1;
 if(console->started&&gui_window_uncovered(gui_terminal_ids[slot],0))term_draw(slot,0);
}

int gui_terminals_refresh(void){
 int covered=0;
 for(int slot=0;slot<GUI_TERMINALS;++slot){
  console_t *t=gui_terminal_console(slot);
  int window=gui_terminal_ids[slot];
  if(!t->open||!t->started||!t->dirty||!gui_window_shown(window))continue;
  if(gui_window_uncovered(window,1))term_draw(slot,0);else covered=1;
 }
 return covered;
}

void gui_terminal_paint(int window){
 int slot=gui_terminal_slot(window);
 if(slot<0||!gui_terminal_console(slot)->started)return;
 gui_terminal_sync_size(slot);
 term_draw(slot,1);
}

void gui_terminal_prompt(void){
 console->started=1;
 print("MAIOS:/# ");
}

/* Guarda o comando digitado (sem repetir o último) e volta ao fim do histórico. */
void gui_history_add(void){
 if(console->command_length&&(!gui_history_count||!streq(console->command,gui_history[(gui_history_count-1)%GUI_HISTORY]))){
  char *slot=gui_history[gui_history_count%GUI_HISTORY];
  for(size_t i=0;i<=console->command_length;++i)slot[i]=console->command[i];
  ++gui_history_count;
 }
 gui_history_position=gui_history_count;
}

/* Troca a linha digitada pelo comando anterior (-1) ou seguinte (+1). */
void gui_history_move(int direction){
 size_t oldest=gui_history_count>GUI_HISTORY?gui_history_count-GUI_HISTORY:0;
 if(direction<0){if(gui_history_position<=oldest)return;--gui_history_position;}
 else{if(gui_history_position>=gui_history_count)return;++gui_history_position;}
 while(console->command_length){--console->command_length;put_char('\b');}
 if(gui_history_position==gui_history_count)return;
 const char *entry=gui_history[gui_history_position%GUI_HISTORY];
 while(entry[console->command_length]&&console->command_length<sizeof(console->command)-1){
  console->command[console->command_length]=entry[console->command_length];put_char(entry[console->command_length]);++console->command_length;
 }
}

/* First time the window opens: empty screen and a prompt. */
static void gui_terminal_begin(void){
 if(console->started)return;
 console_reset();clear_screen();gui_terminal_sync_size(gui_terminal_current);
 gui_terminal_prompt();
}

/* Gives the shell to another terminal, with its directory. */
void gui_terminal_switch(int slot){
 if(slot<0)return;
 if(slot!=gui_terminal_current){
  if(gui_terminal_current>=0){
   console_t *old=gui_terminal_console(gui_terminal_current);
   old->cwd[0]=0;old->dirty=1; /* without the cursor */
   if(disk_ready){scheduler_critical_enter();if(!ext4_pwd(old->cwd,sizeof(old->cwd)))old->cwd[0]=0;scheduler_critical_leave();}
  }
  gui_terminal_current=slot;
  console_t *t=gui_terminal_console(slot);
  /* A new terminal keeps the directory. */
  if(disk_ready&&t->started&&t->cwd[0]){scheduler_critical_enter();(void)ext4_chdir(t->cwd);scheduler_critical_leave();}
  t->dirty=1;
 }
 (void)console_select(gui_terminal_console(slot));
 gui_terminal_begin();
}

/* ---- Programas Linux ------------------------------------------------------- */

/* The command that was running in a terminal ended: back to the prompt. */
void gui_terminal_done(int slot){
 console_t *previous=console_select(gui_terminal_console(slot));
 put_char('\n');gui_terminal_prompt();
 (void)console_select(previous);
}

void gui_programs_poll(void){
 for(int slot=0;slot<GUI_TERMINALS;++slot){
  console_t *t=gui_terminal_console(slot);
  int status;
  if(!t->program||!linux_launch_poll(t->program,&status))continue;
  console_paste_stop(t);
  console_t *previous=console_select(t);
  run_linux_finished(status);
  (void)console_select(previous);
  if(slot==gui_terminal_current&&gui_terminal_active)console_program_unread(t);
  gui_terminal_done(slot);
 }
}

/* As a real terminal that goes away: the program gets SIGHUP. One that goes on
 * without a terminal is no longer ours to wait for. */
void gui_terminal_close(int slot){
 console_t *t=gui_terminal_console(slot);
 if(slot==select_slot)select_clear();
 console_paste_stop(t);
 linux_console_hangup((unsigned int)slot+1u);
 if(t->program)linux_launch_forget(t->program);
 t->program=0;t->finished=0;
 t->open=t->started=0;t->command_length=0;
 terminal_auth_clear(t->command,sizeof(t->command));
 console_t *previous=console_select(t);
 console_reset();clear_screen();
 (void)console_select(previous);
}
