/* Primitivas do desktop: framebuffer, quadro oculto, ponteiro, painel e relógio. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "scheduler.h"
#include "system.h"

uint32_t *gui_fb;
uint8_t gui_desktop_active;
uint32_t gui_pitch, gui_width, gui_height;

/* The desktop is laid out in logical units (gui_ui_width x gui_ui_height) and
 * drawn at gui_ui_scale percent, so large screens get bigger, crisp widgets. */
int gui_ui_scale = 100, gui_ui_width, gui_ui_height;

enum { GUI_CURSOR_SAVE = 64 }; /* largest cursor area saved under the pointer */

static uint32_t gui_cursor_saved[GUI_CURSOR_SAVE * GUI_CURSOR_SAVE];
static int gui_cursor_saved_x, gui_cursor_saved_y, gui_cursor_is_drawn;
static int gui_cursor_saved_width, gui_cursor_saved_height;

/* Cursor image set by the browser (hand over links, I-beam over text...). */
uint32_t gui_custom_cursor[MAIOS_CURSOR_MAX * MAIOS_CURSOR_MAX];
int gui_custom_cursor_active, gui_custom_cursor_hidden;
int gui_custom_cursor_width, gui_custom_cursor_height;
int gui_custom_cursor_hot_x, gui_custom_cursor_hot_y;

void gui_fill_physical(int x,int y,int w,int h,uint32_t c){for(int j=0;j<h;j++)for(int i=0;i<w;i++)gui_pixel(x+i,y+j,c);}

void gui_cursor_restore(void)
{
 if(!gui_cursor_is_drawn)return;
 for(int y=0;y<gui_cursor_saved_height;y++)for(int x=0;x<gui_cursor_saved_width;x++)
  gui_pixel(gui_cursor_saved_x+x,gui_cursor_saved_y+y,gui_cursor_saved[y*GUI_CURSOR_SAVE+x]);
 gui_cursor_is_drawn=0;
}

static void gui_cursor_save(int left,int top,int width,int height)
{
 gui_cursor_saved_x=left;gui_cursor_saved_y=top;
 gui_cursor_saved_width=width;gui_cursor_saved_height=height;
 for(int y=0;y<height;y++)for(int x=0;x<width;x++){
  int px=left+x,py=top+y;
  gui_cursor_saved[y*GUI_CURSOR_SAVE+x]=(px>=0&&py>=0&&(uint32_t)px<gui_width&&(uint32_t)py<gui_height)?
   *(volatile uint32_t*)((uintptr_t)gui_fb+(uint32_t)py*gui_pitch+(uint32_t)px*4):0;
 }
 gui_cursor_is_drawn=1;
}

void gui_cursor_draw(void)
{
 static const char shape[20][13]={
  "#...........","##..........","#W#.........","#WW#........",
  "#WWW#.......","#WWWW#......","#WWWWW#.....","#WWWWWW#....",
  "#WWWWWWW#...","#WWWWWWWW#..","#WWWWWWWWW#.","#WWWWWWWWWW#",
  "......#W#...","......#W#...","......#W#...","......#W#...",
  "......#W#...",".....##W##..",".....#...#..","............"
 };
 if(!gui_fb)return;
 /* Over the browser view (not the taskbar) use the browser's cursor image. */
 if(gui_custom_cursor_active&&gui_mouse_y>=gui_bar_physical()){
  if(gui_custom_cursor_hidden)return;
  int left=gui_mouse_x-gui_custom_cursor_hot_x,top=gui_mouse_y-gui_custom_cursor_hot_y;
  gui_cursor_save(left,top,gui_custom_cursor_width,gui_custom_cursor_height);
  for(int y=0;y<gui_custom_cursor_height;y++)for(int x=0;x<gui_custom_cursor_width;x++){
   int px=left+x,py=top+y;
   if(px<0||py<0||(uint32_t)px>=gui_width||(uint32_t)py>=gui_height)continue;
   uint32_t source=gui_custom_cursor[y*gui_custom_cursor_width+x];
   unsigned int alpha=source>>24;
   if(!alpha)continue;
   uint32_t below=gui_cursor_saved[y*GUI_CURSOR_SAVE+x],inverse=255u-alpha;
   uint32_t rb=((below&0x00ff00ffu)*inverse>>8)&0x00ff00ffu;
   uint32_t g=((below&0x0000ff00u)*inverse>>8)&0x0000ff00u;
   gui_pixel(px,py,(source&0x00ffffffu)+rb+g); /* premultiplied alpha */
  }
  return;
 }
 int scale=gui_width>=1600?2:1,width=12*scale,height=20*scale;
 gui_cursor_save(gui_mouse_x,gui_mouse_y,width,height);
 for(int row=0;row<20;row++)for(int col=0;col<12;col++){
  char pixel=shape[row][col];
  if(pixel=='#'||pixel=='W')gui_fill_physical(gui_mouse_x+col*scale,gui_mouse_y+row*scale,scale,scale,pixel=='#'?0x00000000:0x00ffffff);
 }
}

/* The desktop theme draws straight into the framebuffer; set it up on first use. */
void gui_theme(void){
 static uint32_t *ready;
 if(gui_fb&&ready!=gui_fb){
  theme_init(gui_fb,gui_pitch,(int)gui_width,(int)gui_height);
  /* 1x up to 768 lines, then steps of 0.25 (1080p: 1.5x, i.e. a 1280x720 layout). */
  int scale=(int)gui_height*100/720/25*25;
  if(scale<100)scale=100;
  if(scale>300)scale=300;
  gui_ui_scale=scale;
  gui_ui_width=(int)gui_width*100/scale;
  gui_ui_height=(int)gui_height*100/scale;
  theme_set_scale(scale);
  ready=gui_fb;
 }
}

int gui_bar_physical(void){gui_theme();return GUI_BAR_HEIGHT*gui_ui_scale/100;}

/* Double buffering: a full redraw paints the wallpaper and then every window
 * on top, and doing that on the visible framebuffer makes the screen flicker
 * (most of all while a window is dragged). Such redraws go to this buffer and
 * reach the screen as one copy of the finished frame. */
enum { GUI_BACK_MAX_W = 1920, GUI_BACK_MAX_H = 1200 };

static uint32_t gui_back_buffer[GUI_BACK_MAX_W * GUI_BACK_MAX_H];
static uint32_t *gui_front_fb;
static uint32_t gui_front_pitch;

int gui_offscreen_begin(void)
{
 gui_theme();
 if(!gui_fb||gui_front_fb||gui_width>GUI_BACK_MAX_W||gui_height>GUI_BACK_MAX_H)return 0;
 /* Callers repaint every row they show; the rest of the buffer is stale. */
 gui_front_fb=gui_fb;gui_front_pitch=gui_pitch;
 gui_fb=gui_back_buffer;gui_pitch=gui_width*4;
 theme_init(gui_fb,gui_pitch,(int)gui_width,(int)gui_height);
 return 1;
}

/* Shows physical rows [top, bottom) of the finished frame. */
void gui_offscreen_end(int top,int bottom)
{
 if(!gui_front_fb)return;
 gui_fb=gui_front_fb;gui_pitch=gui_front_pitch;gui_front_fb=0;
 theme_init(gui_fb,gui_pitch,(int)gui_width,(int)gui_height);
 if(top<0)top=0;
 if(bottom>(int)gui_height)bottom=(int)gui_height;
 for(int y=top;y<bottom;++y){
  const uint64_t *from=(const uint64_t*)(gui_back_buffer+(uint32_t)y*gui_width);
  volatile uint64_t *to=(volatile uint64_t*)((uintptr_t)gui_fb+(uint32_t)y*gui_pitch);
  for(uint32_t x=0;x<gui_width/2;++x)to[x]=from[x];
 }
}

/* Monospace text keeps the old 6x8 cell grid, now anti-aliased DejaVu Sans Mono. */
void gui_char(int x,int y,char ch,uint32_t c,int scale){
 gui_theme();
 theme_mono_char(x,y,(unsigned char)ch,6*scale,8*scale,c&0xffffffu);
}

void gui_text(int x,int y,const char*s,uint32_t c,int z){while(*s){gui_char(x,y,*s++,c,z);x+=6*z;}}

/* Taskbar background: wallpaper seen through a dark translucent panel. */
void gui_panel_background(int x,int w){
 int top=0;
 gui_theme();
 theme_wallpaper(x,top,w,GUI_BAR_HEIGHT);
 theme_fill(x,top,w,GUI_BAR_HEIGHT,0,THEME_PANEL,218);
 theme_fill(x,top+GUI_BAR_HEIGHT-1,w,1,0,0xffffff,24);
}

void gui_panel_button(int x,int w,int icon,const char *label,uint32_t color){
 int top=0;
 theme_fill(x,top+4,w,24,8,color,256);
 int text_x=x+10;
 if(icon>=0){theme_icon(icon,x+8,top+7,18);text_x=x+32;}
 theme_text(text_x,top+7,label,14,0xffffff);
}

/* Clock format chosen on the login screen (12 or 24 hours). */
int gui_clock_12h;

void gui_clock_draw(void)
{
 /* "Seg, 07 de dez   13:11" from login_clock: date first, time after it. */
 static uint64_t last_second = (uint64_t)-1;
 static char text[40];
 uint64_t second = scheduler_ticks() / 100;
 if (second != last_second) { last_second = second; login_clock(text, gui_clock_12h); }
 char date[16] = "", time_text[16] = "--:--";
 if (text[0]) {
  size_t i = 0;
  for (; i < 14 && text[i]; ++i) date[i] = text[i];
  date[i] = 0;
  size_t t = 0;
  for (i = 17; text[i] && t < sizeof(time_text) - 1; ++i) time_text[t++] = text[i];
  time_text[t] = 0;
 }
 gui_theme();
 enum { AREA = 300 }; /* cleared every time: the date's width changes */
 int time_w = theme_text_width(time_text, 15), date_w = date[0] ? theme_text_width(date, 13) : 0;
 int box_w = time_w + 24 + (date_w ? date_w + 14 : 0);
 int left = gui_ui_width - box_w - 8, top = 0;
 gui_panel_background(gui_ui_width - AREA, AREA);
 theme_fill(left, top + 4, box_w, 24, 8, 0x2f2c35, 256);
 if (date_w) theme_text(left + 12, top + 7, date, 13, 0xb9b2c0);
 theme_text(left + box_w - 12 - time_w, top + 6, time_text, 15, 0xffffff);
}
