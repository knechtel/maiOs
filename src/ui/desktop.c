/* Área de trabalho: janelas, foco, menu, barra de tarefas e laço principal. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "io.h"
#include "klock.h"
#include "scheduler.h"
#include "system.h"
#include "terminal_auth.h"

static int gui_dragging_window, gui_drag_last_x, gui_drag_last_y;
static int gui_window_pos_x[GUI_WINDOWS], gui_window_pos_y[GUI_WINDOWS];
static uint8_t gui_window_positioned[GUI_WINDOWS];
static int gui_menu_selection;

/* Minimized windows, indexed by window id: 0 = not minimized, otherwise the
 * order in which it was minimized (the taskbar lists them in that order). */
int gui_minimized[GUI_WINDOWS];
static int gui_minimize_serial;

static void gui_draw_scene(int menu,int window);

void gui_window_bounds(int window,int *x,int *y,int *w,int *h)
{
 *w=500;*h=340;
 if(gui_terminal_maximized(window)||(window==4&&gui_editor_maximized)){
  *x=0;*y=GUI_BAR_HEIGHT;*w=gui_ui_width;*h=gui_ui_height-GUI_BAR_HEIGHT-GUI_DOCK_RESERVE;return;
 }
 if(gui_is_terminal(window)){*w=760;*h=470;} /* about 80x23 cells */
 if(window>0&&window<GUI_WINDOWS&&gui_window_positioned[window]){
  *x=gui_window_pos_x[window];*y=gui_window_pos_y[window];
 }else{
  *x=gui_ui_width/2-*w/2;*y=(gui_ui_height+GUI_BAR_HEIGHT-GUI_DOCK_RESERVE)/2-*h/2;
  if(*y<GUI_BAR_HEIGHT+4)*y=GUI_BAR_HEIGHT+4;
 }
}

void gui_terminal_bounds(int *x, int *y, int *w, int *h)
{
 gui_window_bounds(gui_terminal_window(),x,y,w,h);
}

/* Windows on screen, back to front; the last one has the keyboard focus.
 * Minimized and closed windows are not in the stack. */
int gui_stack[GUI_WINDOWS], gui_stack_count;
int gui_terminal_painting; /* gui_draw paints back to front: draw it all */

int gui_window_shown(int window)
{
 for(int i=0;i<gui_stack_count;++i)if(gui_stack[i]==window)return 1;
 return 0;
}

static void gui_unstack(int window)
{
 int kept=0;
 for(int i=0;i<gui_stack_count;++i)if(gui_stack[i]!=window)gui_stack[kept++]=gui_stack[i];
 gui_stack_count=kept;
}

int gui_rects_overlap(int ax,int ay,int aw,int ah,int bx,int by,int bw,int bh)
{
 return ax<bx+bw&&bx<ax+aw&&ay<by+bh&&by<ay+ah;
}

/* Left edge of the minimize button, from the window's right edge: windows
 * that cannot be maximized put it where the maximize button would be. */
static int gui_minimize_offset(int window){return gui_is_terminal(window)||window==4?86:58;}

static void gui_window(int x,int y,int w,int h,const char *title,int window,int focused)
{
 int terminal=gui_is_terminal(window),full=x==0&&w==gui_ui_width;
 int radius=full?0:12;
 uint32_t body=terminal?gui_terminal_background:THEME_WINDOW;
 uint32_t header_top=terminal?0x3b3842:0xf4f2f6,header_bottom=terminal?0x2f2c35:0xe7e4eb;
 uint32_t title_color=terminal?0xf2f0f4:THEME_TEXT;
 if(!focused)title_color=terminal?0x8f8996:THEME_TEXT_MUTED;
 gui_theme();
 if(!full)theme_shadow(x,y,w,h,radius,16,120);
 theme_fill(x,y,w,h,radius,body,256);
 /* Header: the title bar hit area is y..y+28; content starts at y+32. */
 theme_gradient(x,y,w,33,radius,header_top,header_bottom,256);
 theme_fill(x,y+20,w,13,0,header_bottom,256);
 theme_fill(x,y+32,w,1,0,terminal?0x1d1b21:0xd5d1da,256);
 theme_text(x+(w-theme_text_width(title,15))/2,y+7,title,15,title_color);
 /* Buttons keep their hit boxes: close x+w-30, maximize x+w-58, minimize x+w-86. */
 theme_disk(x+w-17,y+15,10,THEME_ACCENT,256);
 theme_icon(THEME_ICON_CLOSE,x+w-27,y+5,20);
 {
  uint32_t button=terminal?0x4a4652:0xd9d5de,glyph=terminal?0xf2f0f4:0x4a4650;
  int minimize=x+w-gui_minimize_offset(window);
  if(terminal||window==4){
   theme_disk(x+w-44,y+15,10,button,256);
   theme_outline(x+w-49,y+10,10,10,2,glyph,256);
  }
  theme_disk(minimize+14,y+15,10,button,256);
  theme_fill(minimize+9,y+16,10,2,1,glyph,256);
 }
 /* Content: square top under the header, rounded bottom like the frame. */
 theme_fill(x+1,y+33,w-2,h-34-radius,0,body,256);
 if(radius)theme_fill(x+1,y+h-2*radius,w-2,2*radius-1,radius-1,body,256);
}

enum { GUI_MENU_BASE_COUNT = 5, GUI_MENU_FIRST_ROW = 37 };

static const char *const gui_menu_labels[] = {
 "Terminal", "Arquivos", "Sobre o maiOS", "Navegador HTTP", "Fechar janela", "NetSurf", "Firefox"
};
static const int gui_menu_windows[] = {1, 2, 3, 5, 0, 6};

static int gui_menu_count(void){return GUI_MENU_BASE_COUNT+gui_netsurf_available+gui_firefox_available;}
static int gui_menu_height(void){return 240+35*(gui_netsurf_available+gui_firefox_available);}

static int gui_menu_window(int row)
{
 if(row<GUI_MENU_BASE_COUNT)return gui_menu_windows[row];
 row-=GUI_MENU_BASE_COUNT;
 if(gui_netsurf_available){if(!row)return 6;--row;}
 if(gui_firefox_available&&!row)return 7;
 return 0;
}

static const char *gui_menu_label(int row)
{
 if(row<GUI_MENU_BASE_COUNT)return gui_menu_labels[row];
 row-=GUI_MENU_BASE_COUNT;
 if(gui_netsurf_available){if(!row)return "NetSurf";--row;}
 if(gui_firefox_available&&!row)return "Firefox";
 return "";
}

static void gui_menu_open(void){
 uint32_t inode;
 gui_menu_selection=0;
 gui_netsurf_available=disk_ready&&ext4_inode_number(gui_netsurf_binary,&inode);
 gui_firefox_available=disk_ready&&ext4_inode_number(gui_firefox_compositor,&inode);
}

static int gui_menu_icon(int window){
 if(gui_is_terminal(window))return THEME_ICON_TERMINAL;
 switch(window){
 case 1:return THEME_ICON_TERMINAL; case 2:return THEME_ICON_FOLDER; case 3:return THEME_ICON_INFO;
 case 5:return THEME_ICON_GLOBE; case 6:return THEME_ICON_NETSURF; case 7:return THEME_ICON_FIREFOX;
 default:return THEME_ICON_CLOSE;
 }
}

static void gui_about_draw(int x,int y,int w){
 theme_icon(THEME_ICON_INFO,x+w/2-32,y+52,64);
 theme_text(x+w/2-theme_text_width("maiOS",34)/2,y+124,"maiOS",34,THEME_TEXT);
 const char *subtitle="Sistema operacional experimental";
 theme_text(x+w/2-theme_text_width(subtitle,16)/2,y+174,subtitle,16,THEME_TEXT_MUTED);
 const char *lines[]={"Kernel x86_64 com ext4, rede e ABI Linux",
  "Firefox, NetSurf, Python e Vim","Vers\343o 0.1"};
 for(int i=0;i<3;++i)
  theme_text(x+w/2-theme_text_width(lines[i],14)/2,y+218+i*24,lines[i],14,i==2?THEME_TEXT_MUTED:THEME_TEXT);
}

/* Brings a window to the front and gives it the keyboard. */
static void gui_focus(int *window,int target){
 if(target<1||target>=GUI_WINDOWS||target==6||target==7)return;
 gui_unstack(target);
 gui_stack[gui_stack_count++]=target;
 *window=target;
 gui_terminal_active=gui_is_terminal(target);
 gui_minimized[target]=0;
 if(gui_terminal_active){gui_terminal_switch(gui_terminal_slot(target));gui_terminal_begin();}
}

/* Takes a window off the screen (closed or minimized); the one behind it
 * gets the focus. */
static void gui_hide(int *window,int target){
 gui_unstack(target);
 *window=gui_stack_count?gui_stack[gui_stack_count-1]:0;
 gui_terminal_active=gui_is_terminal(*window);
 if(gui_terminal_active)gui_terminal_switch(gui_terminal_slot(*window));
}

/* Moves a window from the screen to the taskbar. */
static void gui_minimize(int *window,int target){
 if(target<1||target>=GUI_WINDOWS)return;
 gui_minimized[target]=++gui_minimize_serial;
 gui_hide(window,target);
}

/* The most recently minimized window, or 0. */
static int gui_last_minimized(void){
 int best=0;
 for(int i=1;i<GUI_WINDOWS;++i)if(gui_minimized[i]&&(!best||gui_minimized[i]>gui_minimized[best]))best=i;
 return best;
}

static const char *gui_window_title(int window){
 static const char *const terminals[GUI_TERMINALS]={"Terminal","Terminal 2","Terminal 3","Terminal 4","Terminal 5"};
 if(gui_is_terminal(window))return terminals[gui_terminal_slot(window)];
 switch(window){ case 2:return "Arquivos"; case 4:return "Editor de texto";
 case 5:return "Navegador HTTP"; default:return "Sobre o maiOS";
 }
}

/* Minimized windows sit in the taskbar, right of "Iniciar", oldest first.
 * Draws them when draw is set; returns the one at (x,y), or 0. */
static int gui_taskbar_minimized(int draw,int x,int y){
 enum { FIRST_X = 140, GAP = 6, CLOCK_AREA = 308 };
 int left=FIRST_X,previous=0;
 gui_theme();
 for(;;){
  int next=0;
  for(int i=1;i<GUI_WINDOWS;++i)
   if(gui_minimized[i]>previous&&(!next||gui_minimized[i]<gui_minimized[next]))next=i;
  if(!next)return 0;
  previous=gui_minimized[next];
  const char *label=gui_window_title(next);
  int w=32+theme_text_width(label,14)+12;
  if(left+w>gui_ui_width-CLOCK_AREA)return 0;
  int icon=next==4?THEME_ICON_EDITOR:gui_menu_icon(next);
  if(draw){
   gui_panel_button(left,w,icon,label,0x3a3641);
   theme_outline(left,4,w,24,8,0xffffff,40);
  }
  else if(x>=left&&x<left+w&&y>=4&&y<28)return next;
  left+=w+GAP;
 }
}

/* Closes the focused window. The editor may refuse once to warn about
 * unsaved changes. */
static void gui_close_focused(int *window,size_t *command_length){
 int target=*window;
 if(!target)return;
 if(target==4){
  if(!gui_editor_close())return;
  gui_hide(window,4);
  if(gui_window_shown(gui_editor_return_window))gui_focus(window,gui_editor_return_window);
  return;
 }
 if(gui_is_terminal(target)){
  if(pacman_job_owns(gui_terminal_slot(target)))pacman_job_detach();
  gui_terminal_switch(gui_terminal_slot(target));
  *command_length=0;gui_terminal_close();gui_terminals[gui_terminal_slot(target)].maximized=0;
 }
 gui_minimized[target]=0;
 gui_hide(window,target);
}

/* Topmost window under a point, or 0. */
static int gui_window_at(int x,int y){
 for(int i=gui_stack_count-1;i>=0;--i){
  int wx,wy,ww,wh;gui_window_bounds(gui_stack[i],&wx,&wy,&ww,&wh);
  if(x>=wx&&x<wx+ww&&y>=wy&&y<wy+wh)return gui_stack[i];
 }
 return 0;
}

/* Opens the selected file (or a new one) in the editor, which edits one file
 * at a time: if it is already open, it just comes to the front. */
static void gui_files_edit(int *window,int create){
 if(gui_minimized[4]||gui_window_shown(4)){gui_focus(window,4);return;}
 if(create?gui_editor_open(1,gui_files_path,0):
    gui_editor_open(0,gui_files_path,gui_files_entries[gui_files_selected].name)){
  gui_editor_return_window=2;gui_focus(window,4);
 }
}

/* Opens another terminal window, a little below and right of the last one.
 * With every terminal already open, brings the newest one to the front. */
static void gui_terminal_new(int *window){
 int slot=-1,open=0;
 for(int i=0;i<GUI_TERMINALS;++i){if(gui_terminals[i].open)++open;else if(slot<0)slot=i;}
 if(slot<0){
  for(int i=gui_stack_count-1;i>=0;--i)if(gui_is_terminal(gui_stack[i])){gui_focus(window,gui_stack[i]);return;}
  int best=0;
  for(int i=1;i<GUI_WINDOWS;++i)if(gui_is_terminal(i)&&gui_minimized[i]&&(!best||gui_minimized[i]>gui_minimized[best]))best=i;
  if(best)gui_focus(window,best);
  return;
 }
 int id=gui_terminal_ids[slot];
 gui_terminal_t *t=&gui_terminals[slot];
 t->open=1;t->started=0;t->maximized=0;t->command_length=0;t->cwd[0]=0;
 if(slot==gui_terminal_current){gui_terminal_started=0;gui_command_length=0;}
 gui_minimized[id]=0;
 gui_window_positioned[id]=0;
 int x,y,w,h;gui_window_bounds(id,&x,&y,&w,&h);
 x+=open*30;y+=open*30;
 if(x+w>gui_ui_width)x=gui_ui_width-w;
 if(y+h>gui_ui_height-GUI_DOCK_RESERVE)y=GUI_BAR_HEIGHT+4;
 gui_window_pos_x[id]=x;gui_window_pos_y[id]=y;gui_window_positioned[id]=1;
 gui_focus(window,id);
}

/* The dock's terminal icon: a new terminal when one already has the focus
 * or none is open, otherwise the frontmost (or last minimized) terminal. */
static void gui_terminal_dock(int *window){
 if(!gui_is_terminal(*window)){
  for(int i=gui_stack_count-1;i>=0;--i)if(gui_is_terminal(gui_stack[i])){gui_focus(window,gui_stack[i]);return;}
  int best=0;
  for(int i=1;i<GUI_WINDOWS;++i)if(gui_is_terminal(i)&&gui_minimized[i]&&(!best||gui_minimized[i]>gui_minimized[best]))best=i;
  if(best){gui_focus(window,best);return;}
 }
 gui_terminal_new(window);
}

/* Opens what the menu or the dock asked for. */
static void gui_open_target(int *window,int target){
 if(target==1){gui_terminal_dock(window);return;}
 if(target==6){gui_netsurf_launch();return;}
 if(target==7){gui_firefox_launch();return;}
 if(target==2&&!gui_window_shown(2))gui_files_refresh(".");
 gui_focus(window,target);
}

void gui_draw(int menu,int window){
 int offscreen=gui_offscreen_begin();
 gui_draw_scene(menu,window);
 if(offscreen)gui_offscreen_end(0,(int)gui_height);
}

static void gui_draw_scene(int menu,int window){
 gui_theme();
 theme_wallpaper(0,GUI_BAR_HEIGHT,gui_ui_width,gui_ui_height-GUI_BAR_HEIGHT);
 for(int i=0;i<gui_stack_count;++i){
  int shown=gui_stack[i];
  int wx,wy,ww,wh;gui_window_bounds(shown,&wx,&wy,&ww,&wh);
  gui_window(wx,wy,ww,wh,gui_window_title(shown),shown,shown==window);
  if(gui_is_terminal(shown)){
   theme_text(wx+14,wy+8,"F2 maximiza  F3 minimiza  F4 novo",12,0x9d95a3);
   if(gui_terminal_slot(shown)==gui_terminal_current){
    gui_terminal_sync_size();
    gui_terminal_painting=1;
    gui_terminal_flush(1);
    gui_terminal_painting=0;
   }else gui_terminal_paint_saved(shown);
  }
  else if(shown==2)gui_files_draw(wx,wy);
  else if(shown==4)gui_editor_draw(wx,wy,ww,wh);
  else if(shown==5)gui_browser_draw(wx,wy);
  else gui_about_draw(wx,wy,ww);
 }
 gui_panel_background(0,gui_ui_width);
 gui_panel_button(8,122,THEME_ICON_GRID,"Iniciar",menu?THEME_ACCENT_DARK:THEME_ACCENT);
 gui_taskbar_minimized(1,0,0);
 gui_clock_draw();
 gui_dock_draw(window);
 if(menu){
  int height=gui_menu_height(),top=GUI_BAR_HEIGHT+4; /* drops down from the bar */
  theme_shadow(8,top,220,height,14,16,150);
  theme_fill(8,top,220,height,14,0x2a2730,248);
  theme_outline(8,top,220,height,14,0xffffff,30);
  theme_text(22,top+8,"Aplicativos",13,0xa49dab);
  theme_fill(14,top+GUI_MENU_FIRST_ROW+gui_menu_selection*35,208,31,9,THEME_ACCENT,256);
  for(int i=0;i<gui_menu_count();++i){
   int row_top=top+GUI_MENU_FIRST_ROW+i*35;
   theme_icon(gui_menu_icon(gui_menu_window(i)),22,row_top+4,22);
   theme_text(54,row_top+6,gui_menu_label(i),15,0xffffff);
  }
 }
 gui_cursor_draw();
}

void win_desktop(void){
 if(gui_desktop_active)return;
 if(!gui_fb||gui_width<640||gui_height<480){print("Framebuffer grafico indisponivel; inicie pelo alvo run-grub.\n");return;}
 gui_desktop_active=1;
 gui_mouse_x=(int)gui_width/2;gui_mouse_y=(int)gui_height/2;gui_mouse_init();gui_theme();int menu=0,window=0,browser_was_open=0;gui_menu_open();gui_draw(menu,window);
 int dock_key=-1;uint64_t dock_next=0;
 int old_x=gui_mouse_x,old_y=gui_mouse_y;
 while(local_session_active){
  int click=gui_mouse_poll();
  /* Once Firefox or NetSurf owns the display, the desktop must not repaint
   * over its framebuffer or consume clicks intended for the Wayland client. */
  if(gui_netsurf_active){gui_firefox_splash();browser_was_open=1;kernel_lock_wait_interrupt();continue;}
  if(browser_was_open){browser_was_open=0;gui_cursor_restore();gui_draw(menu,window);}
  if(gui_dragging_window&&!(gui_mouse_buttons&1))gui_dragging_window=0;
  if(gui_dragging_window&&(gui_mouse_buttons&1)){
   int dx=gui_logical(gui_mouse_x)-gui_drag_last_x,dy=gui_logical(gui_mouse_y)-gui_drag_last_y;
   int wx,wy,ww,wh;gui_window_bounds(gui_dragging_window,&wx,&wy,&ww,&wh);
   if(dx||dy){
    wx+=dx;wy+=dy;
    if(wx<0)wx=0;if(wy<GUI_BAR_HEIGHT)wy=GUI_BAR_HEIGHT;
    if(wx+ww>gui_ui_width)wx=gui_ui_width-ww;
    if(wy+28>gui_ui_height)wy=gui_ui_height-28;
    gui_window_pos_x[gui_dragging_window]=wx;gui_window_pos_y[gui_dragging_window]=wy;
    gui_window_positioned[gui_dragging_window]=1;
    gui_drag_last_x=gui_logical(gui_mouse_x);gui_drag_last_y=gui_logical(gui_mouse_y);
    gui_cursor_restore();gui_draw(menu,window);old_x=gui_mouse_x;old_y=gui_mouse_y;
   }
  }
  if(click){
   int x=gui_logical(gui_mouse_x),y=gui_logical(gui_mouse_y),wx=gui_ui_width/2-250,wy=gui_ui_height/2-170,ww=500,wh=340;
   int menu_row=y-(GUI_BAR_HEIGHT+4+GUI_MENU_FIRST_ROW);
   int in_menu=menu&&x>=8&&x<228&&menu_row>=0&&menu_row<gui_menu_count()*35;
   int dock_target=in_menu||menu?-1:gui_dock_hit(window,x,y);
   int bar_target=in_menu||y>=GUI_BAR_HEIGHT?0:gui_taskbar_minimized(0,x,y);
   /* A click on a window behind the focused one brings it to the front and
      also acts on what was clicked, such as its close button. */
   if(!in_menu&&dock_target<0&&!bar_target){
    int hit=gui_window_at(x,y);
    if(hit&&hit!=window)gui_focus(&window,hit);
   }
   if(window)gui_window_bounds(window,&wx,&wy,&ww,&wh);
   if(in_menu){
    gui_menu_selection=menu_row/35;
    int target=gui_menu_window(gui_menu_selection);
    menu=0;
    if(target==1)gui_terminal_new(&window);
    else if(target)gui_open_target(&window,target);
    else gui_close_focused(&window,&gui_command_length); /* "Fechar janela" */
   }
   else if(bar_target){menu=0;gui_focus(&window,bar_target);}
   else if(dock_target>=0){
    if(dock_target!=window||dock_target==1)gui_open_target(&window,dock_target);
   }
   else if(window&&x>=wx+ww-30&&x<wx+ww&&y>=wy&&y<wy+28){gui_close_focused(&window,&gui_command_length);menu=0;}
   else if(window&&x>=wx+ww-gui_minimize_offset(window)&&x<wx+ww-gui_minimize_offset(window)+28&&y>=wy&&y<wy+28){menu=0;gui_minimize(&window,window);}
   else if(window==4&&x>=wx+ww-58&&x<wx+ww-30&&y>=wy&&y<wy+28){gui_editor_maximized=!gui_editor_maximized;}
   else if(window==5&&!menu&&
           x>=wx+GUI_BROWSER_SLASH_X&&x<wx+GUI_BROWSER_SLASH_X+GUI_BROWSER_SLASH_WIDTH&&
           y>=wy+GUI_BROWSER_SLASH_Y&&y<wy+GUI_BROWSER_SLASH_Y+GUI_BROWSER_SLASH_HEIGHT){
    gui_browser_key('/');
   }
   else if(window==2&&x>=wx+4&&x<wx+129&&y>=wy+62&&y<wy+93){gui_files_refresh("/");}
   else if(window==2&&x>=wx+4&&x<wx+129&&y>=wy+93&&y<wy+123){gui_files_refresh("..");}
   else if(window==2&&x>=wx+135&&x<wx+487&&y>=wy+70&&y<wy+70+GUI_FILES_ROWS*27){int index=gui_files_scroll+(y-wy-70)/27;if(index<gui_files_count){if(index==gui_files_selected){if(gui_files_entries[index].directory)gui_files_open_selected();else gui_files_edit(&window,0);}else gui_files_selected=index;}}
   else if(gui_is_terminal(window)&&x>=wx+ww-58&&x<wx+ww-30&&y>=wy&&y<wy+28){gui_terminals[gui_terminal_slot(window)].maximized^=1;}
   else if(window&&y>=wy&&y<wy+28&&x>=wx+8&&x<wx+ww-gui_minimize_offset(window)&&
           !(gui_terminal_maximized(window)||(window==4&&gui_editor_maximized))){
    gui_dragging_window=window;gui_drag_last_x=x;gui_drag_last_y=y;
   }
   else if(y<GUI_BAR_HEIGHT&&x<140){menu=!menu;if(menu)gui_menu_open();}
   gui_cursor_restore();gui_draw(menu,window);old_x=gui_mouse_x;old_y=gui_mouse_y;
  }
  if(old_x!=gui_mouse_x||old_y!=gui_mouse_y){
   gui_cursor_restore();old_x=gui_mouse_x;old_y=gui_mouse_y;gui_cursor_draw();
   /* Dock magnification follows the pointer, at most every other tick. */
   int key=gui_dock_hover_key(window);
   if(key!=dock_key&&scheduler_ticks()>=dock_next){
    dock_key=key;dock_next=scheduler_ticks()+2;
    if(!gui_dragging_window)gui_dock_refresh(menu,window);
   }
  }else if(dock_key!=gui_dock_hover_key(window)&&scheduler_ticks()>=dock_next){
   dock_key=gui_dock_hover_key(window);dock_next=scheduler_ticks()+2;
   if(!gui_dragging_window)gui_dock_refresh(menu,window);
  }
  if ((scheduler_ticks() % 100) == 0) { gui_cursor_restore(); gui_clock_draw(); gui_cursor_draw(); }
  if(!gui_netsurf_active&&(keyboard_unread_waiting()||((inb(0x64)&1)&&!(inb(0x64)&0x20)))){
   char key=read_key();
   if(!key)continue;
   if((uint8_t)key==0x8b && window==4){gui_editor_maximized=!gui_editor_maximized;gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x8c && (window||gui_last_minimized())){
    /* F3 minimizes the focused window; with none, restores the last one. */
    if(window)gui_minimize(&window,window);else gui_focus(&window,gui_last_minimized());
    menu=0;gui_cursor_restore();gui_draw(menu,window);
   }
   else if((uint8_t)key==0x8b && gui_terminal_active){gui_terminals[gui_terminal_slot(window)].maximized^=1;gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x8d && gui_terminal_active){gui_terminal_new(&window);gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x1b && !window && gui_last_minimized()){gui_focus(&window,gui_last_minimized());gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x1b){if(window){gui_close_focused(&window,&gui_command_length);gui_cursor_restore();gui_draw(menu,window);}else break;}
   else if(menu&&((uint8_t)key==0x80||(uint8_t)key==0x81)){
    gui_menu_selection=(gui_menu_selection+((uint8_t)key==0x80?gui_menu_count()-1:1))%gui_menu_count();
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(menu&&key=='\n'){
    int target=gui_menu_window(gui_menu_selection);
    menu=0;
    if(target==1)gui_terminal_new(&window);
    else if(target)gui_open_target(&window,target);
    else gui_close_focused(&window,&gui_command_length);
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(window==5&&!menu){
    if(key=='\n'){
     gui_browser_status="Carregando...";
     gui_cursor_restore();gui_draw(menu,window);
     gui_browser_fetch();
    }else gui_browser_key(key);
   }
   else if(window==4&&!menu){gui_editor_key(key);gui_cursor_restore();gui_draw(menu,window);}
   else if(window==2&&!menu){
    if((uint8_t)key==0x80)gui_files_select(-1);
    else if((uint8_t)key==0x81)gui_files_select(1);
    else if(key=='\n'){if(gui_files_count&&gui_files_entries[gui_files_selected].directory)gui_files_open_selected();else if(gui_files_count)gui_files_edit(&window,0);}
    else if((uint8_t)key==0x8d)gui_files_edit(&window,1);
    else if(key=='\b')gui_files_refresh("..");
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(gui_terminal_active&&pacman_job_owns(gui_terminal_current)){
    if(key==3&&!pacman_job_cancel){pacman_job_cancel=1;print("^C (cancelando o pacman...)\n");}
   }
   else if(gui_terminal_active){
    if(key=='\n'){
     put_char('\n');gui_command[gui_command_length]=0;
     gui_history_add();
     if(streq(gui_command,"edit")||starts_with(gui_command,"edit ")){
      const char *arg=gui_command+4;while(*arg==' ')++arg;
      char resolved[512],previous[512],name[64];int ok=0;
      if(!*arg)print("Uso: edit ARQUIVO\n");
      else if(gui_minimized[4]||gui_window_shown(4))print("Restaure ou feche o editor aberto.\n");
      else if(!disk_ready)print("Disco indisponivel.\n");
      else if(!ext4_resolve_path(arg,resolved,sizeof(resolved),1))print("Caminho invalido.\n");
      else {
       size_t len=0,slash=0;while(resolved[len]){if(resolved[len]=='/')slash=len;++len;}
       size_t n=len-slash-1;
       if(!n||n>=sizeof(name))print("Nome de arquivo invalido.\n");
       else {for(size_t i=0;i<n;++i)name[i]=resolved[slash+1+i];name[n]=0;if(slash==0)resolved[1]=0;else resolved[slash]=0;
        scheduler_critical_enter();
        if(ext4_pwd(previous,sizeof(previous))&&ext4_chdir(resolved)){
         int type=ext4_entry_type(name);(void)ext4_chdir(previous);
         if(type==1)ok=gui_editor_open(0,resolved,name);
         else if(type==0){ok=gui_editor_open(1,resolved,0);if(ok){for(size_t i=0;i<=n;++i)gui_editor_name[i]=name[i];gui_editor_new=0;gui_editor_dirty=1;gui_editor_status="CTRL S SALVA   ESC VOLTA";}}
        }
        scheduler_critical_leave();
        if(!ok)print("Nao foi possivel abrir o arquivo no editor.\n");
       }
      }
      gui_console_char('\n');gui_terminal_prompt();
      if(ok){gui_editor_return_window=window;gui_focus(&window,4);gui_cursor_restore();gui_draw(menu,window);}
     }else {execute_command(gui_command);if(local_session_active&&!pacman_job_owns(gui_terminal_current)){gui_console_char('\n');gui_terminal_prompt();}}
     gui_command_length=0;
    }
    else if(key=='\t'){
     size_t first=0;while(first<gui_command_length&&gui_command[first]!=' ')++first;
     gui_command_length=first<gui_command_length?autocomplete_argument(gui_command,gui_command_length):autocomplete_command(gui_command,gui_command_length);
    }
    else if(key=='\b'&&gui_command_length){--gui_command_length;put_char('\b');}
    else if((uint8_t)key==0x80||(uint8_t)key==0x81)gui_history_move((uint8_t)key==0x80?-1:1);
    else if((uint8_t)key>=0x20&&(uint8_t)key<0x7f&&gui_command_length<sizeof(gui_command)-1){gui_command[gui_command_length++]=key;put_char(key);}
   }else if(key=='\n'&&!menu){
    menu=1;gui_menu_open();
   }
   if(!gui_terminal_active&&!gui_netsurf_active){gui_cursor_restore();gui_draw(menu,window);}
  }
  if(serial_console_ready&&(inb(0x3FD)&1)){if(inb(0x3F8)==27)break;}
  pacman_job_drain();
  kernel_lock_wait_interrupt();
 }
 pacman_job_detach();
 gui_terminal_active=0;for(int i=0;i<GUI_WINDOWS;++i)gui_minimized[i]=0;gui_stack_count=0;
 gui_terminal_started=0;gui_command_length=0;gui_terminal_current=-1;
 for(int i=0;i<GUI_TERMINALS;++i){
  gui_terminals[i].open=gui_terminals[i].started=gui_terminals[i].maximized=0;
  terminal_auth_clear(gui_terminals[i].command,sizeof(gui_terminals[i].command));
  gui_terminals[i].command_length=0;
 }
 if(!local_session_active){
  terminal_auth_clear(gui_command,sizeof(gui_command));
  terminal_auth_clear(gui_history,sizeof(gui_history));gui_history_count=gui_history_position=0;
  terminal_auth_clear(gui_editor_text,sizeof(gui_editor_text));
  terminal_auth_clear(gui_browser_url,sizeof(gui_browser_url));
  terminal_auth_clear(gui_browser_response,sizeof(gui_browser_response));
  terminal_auth_clear(gui_browser_text,sizeof(gui_browser_text));
  gui_browser_length=gui_browser_scroll=0;
  gui_browser_status="Digite um endereco HTTP e pressione Enter.";
  gui_editor_length=0;gui_editor_dirty=0;gui_editor_ask_close=0;gui_minimized[4]=0;
 }
 gui_desktop_active=0;clear_screen();print("Desktop encerrado.\n");
}
