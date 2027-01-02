/* Área de trabalho: janelas, foco, menu, barra de tarefas e laço principal. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "gui_clipboard.h"
#include "io.h"
#include "klock.h"
#include "scheduler.h"
#include "system.h"
#include "terminal_auth.h"

/* Window being dragged, with which button and, for a resize, by which edges. */
static int gui_drag_window, gui_drag_button, gui_drag_last_x, gui_drag_last_y;
static int gui_drag_side_x, gui_drag_side_y;
int gui_resizing;
static int gui_window_pos_x[GUI_WINDOWS], gui_window_pos_y[GUI_WINDOWS];
static int gui_window_size_w[GUI_WINDOWS], gui_window_size_h[GUI_WINDOWS]; /* 0: the default */
static uint8_t gui_window_positioned[GUI_WINDOWS];
static uint8_t gui_maximized[GUI_WINDOWS];
static uint8_t gui_floating[GUI_WINDOWS]; /* stays out of the tiling, by choice or by layout */
static int gui_menu_selection;

gui_config_t gui_config;
int gui_config_changed;

/* Minimized windows, indexed by window id: 0 = not minimized, otherwise the
 * order in which it was minimized (the taskbar lists them in that order). */
int gui_minimized[GUI_WINDOWS];
static int gui_minimize_serial;

static void gui_draw_scene(int menu,int window);

static int gui_dock_reserve(void)
{
 return gui_config.dock==GUI_DOCK_ON||(gui_config.dock==GUI_DOCK_AUTO&&!gui_config.tiling)?GUI_DOCK_RESERVE:0;
}

static int gui_tile_gap(void){return 2*gui_config.gaps_in;}

/* Space shared by the tiled windows, borders included. */
static tile_rect_t gui_tile_area(void)
{
 int gap=gui_config.gaps_out;
 return (tile_rect_t){gap,GUI_BAR_HEIGHT+gap,gui_ui_width-2*gap,
                      gui_ui_height-GUI_BAR_HEIGHT-gui_dock_reserve()-2*gap};
}

void gui_window_bounds(int window,int *x,int *y,int *w,int *h)
{
 tile_rect_t tile;
 int terminal=gui_is_terminal(window);
 *w=terminal?760:500;*h=terminal?470:340; /* terminal: about 80x23 cells */
 if(gui_is_app(window))gui_app_size(window,w,h);
 if(window<1||window>=GUI_WINDOWS){*x=*y=0;return;}
 if(gui_maximized[window]){
  *x=0;*y=GUI_BAR_HEIGHT;*w=gui_ui_width;*h=gui_ui_height-GUI_BAR_HEIGHT-gui_dock_reserve();return;
 }
 if(tile_rect(window,gui_tile_area(),gui_tile_gap(),&tile)){
  int border=gui_config.border_size;
  *x=tile.x+border;*y=tile.y+border;*w=tile.w-2*border;*h=tile.h-2*border;
  if(*w<1)*w=1;
  if(*h<1)*h=1;
  return;
 }
 if(gui_window_size_w[window]){*w=gui_window_size_w[window];*h=gui_window_size_h[window];}
 if(gui_window_positioned[window]){
  *x=gui_window_pos_x[window];*y=gui_window_pos_y[window];
 }else{
  *x=gui_ui_width/2-*w/2;*y=(gui_ui_height+GUI_BAR_HEIGHT-GUI_DOCK_RESERVE)/2-*h/2;
  if(*y<GUI_BAR_HEIGHT+4)*y=GUI_BAR_HEIGHT+4;
 }
}

/* Tiled windows only have a title bar when the configuration asks for it. */
int gui_window_header(int window){return gui_config.titlebar||!tile_workspace(window);}

void gui_content_bounds(int window,int *x,int *y,int *w,int *h)
{
 gui_window_bounds(window,x,y,w,h);
 if(!gui_window_header(window)){*y-=32;*h+=32;}
}

int gui_stacks[TILE_WORKSPACES + 1][GUI_WINDOWS], gui_stack_counts[TILE_WORKSPACES + 1];
int gui_workspace = 1;
int gui_terminal_painting; /* gui_draw paints back to front: draw it all */
int gui_menu_shown;

/* Workspace of an open window; 0 when it is closed or minimized. */
static int gui_window_workspace(int window)
{
 for(int ws=1;ws<=TILE_WORKSPACES;++ws)
  for(int i=0;i<gui_stack_counts[ws];++i)if(gui_stacks[ws][i]==window)return ws;
 return 0;
}

int gui_window_shown(int window){return gui_window_workspace(window)==gui_workspace;}
int gui_window_exists(int window){return gui_minimized[window]||gui_window_workspace(window);}

static void gui_unstack(int window)
{
 int ws=gui_window_workspace(window),kept=0;
 if(!ws)return;
 for(int i=0;i<gui_stack_counts[ws];++i)if(gui_stacks[ws][i]!=window)gui_stacks[ws][kept++]=gui_stacks[ws][i];
 gui_stack_counts[ws]=kept;
}

/* Tiled windows stay behind the floating and maximized ones, whatever the focus. */
int gui_draw_order(int *order)
{
 int count=0;
 for(int front=0;front<2;++front)
  for(int i=0;i<gui_stack_count;++i){
   int window=gui_stack[i],above=gui_maximized[window]||!tile_workspace(window);
   if(above==front)order[count++]=window;
  }
 return count;
}

/* On "auto" the dock makes room for tiled windows, which use the whole screen. */
int gui_dock_visible(void)
{
 if(gui_config.dock!=GUI_DOCK_AUTO)return gui_config.dock==GUI_DOCK_ON;
 if(gui_config.tiling)
  for(int i=0;i<gui_stack_count;++i)
   if(tile_workspace(gui_stack[i])||gui_maximized[gui_stack[i]])return 0;
 return 1;
}

int gui_rects_overlap(int ax,int ay,int aw,int ah,int bx,int by,int bw,int bh)
{
 return ax<bx+bw&&bx<ax+aw&&ay<by+bh&&by<ay+ah;
}

static void gui_window(int x,int y,int w,int h,const char *title,int window,int focused)
{
 int terminal=gui_is_terminal(window)||gui_is_app(window),full=gui_maximized[window],border=gui_config.border_size;
 int radius=full?0:gui_config.rounding;
 uint32_t body=gui_is_app(window)?0x1d1b21:terminal?gui_terminal_background:THEME_WINDOW;
 uint32_t header_top=terminal?0x3b3842:0xf4f2f6,header_bottom=terminal?0x2f2c35:0xe7e4eb;
 uint32_t title_color=terminal?0xf2f0f4:THEME_TEXT;
 if(!focused)title_color=terminal?0x8f8996:THEME_TEXT_MUTED;
 gui_theme();
 if(!full&&!tile_workspace(window))theme_shadow(x,y,w,h,radius,16,120);
 if(!full&&gui_config.tiling&&border)
  theme_fill(x-border,y-border,w+2*border,h+2*border,radius?radius+border:0,
             focused?gui_config.active_border:gui_config.inactive_border,256);
 theme_fill(x,y,w,h,radius,body,256);
 if(!gui_window_header(window))return;
 /* Header: the title bar hit area is y..y+28; content starts at y+32. */
 theme_gradient(x,y,w,33,radius,header_top,header_bottom,256);
 theme_fill(x,y+20,w,13,0,header_bottom,256);
 theme_fill(x,y+32,w,1,0,terminal?0x1d1b21:0xd5d1da,256);
 theme_text(x+(w-theme_text_width(title,15))/2,y+7,title,15,title_color);
 /* Buttons keep their hit boxes: close x+w-30, maximize x+w-58, minimize x+w-86. */
 uint32_t button=terminal?0x4a4652:0xd9d5de,glyph=terminal?0xf2f0f4:0x4a4650;
 theme_disk(x+w-17,y+15,10,THEME_ACCENT,256);
 theme_icon(THEME_ICON_CLOSE,x+w-27,y+5,20);
 theme_disk(x+w-44,y+15,10,button,256);
 theme_outline(x+w-49,y+10,10,10,2,glyph,256);
 theme_disk(x+w-72,y+15,10,button,256);
 theme_fill(x+w-77,y+16,10,2,1,glyph,256);
 if(gui_is_terminal(window)&&w>=620)theme_text(x+14,y+8,"F2 maximiza  F3 minimiza  F4 novo",12,0x9d95a3);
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

static void gui_apps_find(void){
 uint32_t inode;
 gui_netsurf_available=disk_ready&&ext4_inode_number(gui_netsurf_binary,&inode);
 gui_firefox_available=disk_ready&&ext4_inode_number(gui_firefox_compositor,&inode);
}

static void gui_menu_open(void){gui_menu_selection=0;gui_apps_find();}

static int gui_menu_icon(int window){
 if(gui_is_terminal(window))return THEME_ICON_TERMINAL;
 switch(window){
 case 2:return THEME_ICON_FOLDER; case 3:return THEME_ICON_INFO;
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

/* The last tiled window of a workspace to have the focus, or 0. */
static int gui_last_tiled(int ws){
 for(int i=gui_stack_counts[ws]-1;i>=0;--i)if(tile_workspace(gui_stacks[ws][i]))return gui_stacks[ws][i];
 return 0;
}

/* Puts a window that is on no workspace on this one, with the focus there. */
static void gui_place(int ws,int target){
 if(gui_config.tiling&&!gui_floating[target])
  (void)tile_insert(ws,target,gui_last_tiled(ws),gui_tile_area(),gui_tile_gap());
 gui_stacks[ws][gui_stack_counts[ws]++]=target;
}

/* Gives the keyboard to the window on top of the current workspace, if any. */
static void gui_focus_top(int *window){
 *window=gui_stack_count?gui_stack[gui_stack_count-1]:0;
 gui_terminal_active=gui_is_terminal(*window);
 gui_browser_focused=gui_is_app(*window);
 if(gui_terminal_active)gui_terminal_switch(gui_terminal_slot(*window));
}

static void gui_workspace_show(int *window,int ws){
 if(ws<1||ws>TILE_WORKSPACES)return;
 gui_workspace=ws;
 gui_focus_top(window);
}

/* Brings a window to the front and gives it the keyboard, going to the
 * workspace it is on. A closed or minimized one opens on the current one. */
static void gui_focus(int *window,int target){
 if(target<1||target>=GUI_WINDOWS)return;
 int ws=gui_window_workspace(target);
 if(!gui_window_exists(target)){gui_maximized[target]=0;gui_floating[target]=!gui_config.tiling||target==3;}
 if(ws){gui_workspace=ws;gui_unstack(target);gui_stack[gui_stack_count++]=target;}
 else gui_place(gui_workspace,target);
 gui_minimized[target]=0;
 /* A tile reached behind a maximized window would be invisible. */
 if(tile_workspace(target))
  for(int i=0;i<gui_stack_count;++i)if(gui_stack[i]!=target)gui_maximized[gui_stack[i]]=0;
 gui_focus_top(window);
}

/* Takes a window off its workspace (closed or minimized); the one focused
 * before it gets the keyboard. */
static void gui_hide(int *window,int target){
 gui_unstack(target);
 tile_remove(target);
 gui_focus_top(window);
}

/* Moves a window from the screen to the taskbar. */
static void gui_minimize(int *window,int target){
 if(target<1||target>=GUI_WINDOWS||!gui_window_shown(target))return;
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
 static const char *const terminals[GUI_TERMINALS]={"Terminal","Terminal 2","Terminal 3","Terminal 4","Terminal 5",
  "Terminal 6","Terminal 7","Terminal 8","Terminal 9","Terminal 10"};
 if(gui_is_terminal(window))return terminals[gui_terminal_slot(window)];
 switch(window){ case 2:return "Arquivos"; case 4:return "Editor de texto";
 case 5:return "Navegador HTTP"; case 6:return "NetSurf"; case 7:return "Firefox"; default:return "Sobre o maiOS";
 }
}

/* The current workspace and those with windows, right of "Iniciar". Draws them
 * when draw is set; returns the one at (x,y), or 0. right gets their end. */
static int gui_taskbar_workspaces(int draw,int x,int y,int *right){
 enum { FIRST_X = 140, WIDTH = 26, GAP = 4 };
 int left=FIRST_X,hit=0;
 for(int ws=1;ws<=TILE_WORKSPACES;++ws){
  if(ws!=gui_workspace&&!gui_stack_counts[ws])continue;
  if(draw){
   char label[3]={(char)('0'+ws%10),0,0};
   if(ws==10){label[0]='1';label[1]='0';}
   theme_fill(left,4,WIDTH,24,8,ws==gui_workspace?THEME_ACCENT:0x3a3641,256);
   theme_text(left+(WIDTH-theme_text_width(label,14))/2,7,label,14,0xffffff);
  }else if(x>=left&&x<left+WIDTH&&y>=4&&y<28)hit=ws;
  left+=WIDTH+GAP;
 }
 *right=left;
 return hit;
}

/* Minimized windows sit in the taskbar, after the workspaces, oldest first.
 * Draws them when draw is set; returns the one at (x,y), or 0. */
static int gui_taskbar_minimized(int draw,int x,int y){
 enum { GAP = 6, CLOCK_AREA = 308 };
 int left,previous=0;
 gui_theme();
 (void)gui_taskbar_workspaces(0,-1,-1,&left);
 left+=GAP;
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
static void gui_close_focused(int *window){
 int target=*window;
 if(!target)return;
 if(target==4){
  if(!gui_editor_close())return;
  gui_hide(window,4);
  if(gui_window_exists(gui_editor_return_window)&&!gui_minimized[gui_editor_return_window])gui_focus(window,gui_editor_return_window);
  return;
 }
 if(gui_is_terminal(target)){
  if(pacman_job_owns(gui_terminal_slot(target)))pacman_job_detach();
  gui_terminal_close(gui_terminal_slot(target));
 }
 if(gui_is_app(target))gui_app_quit(target);
 gui_minimized[target]=0;
 gui_hide(window,target);
}

int gui_window_at(int x,int y){
 int order[GUI_WINDOWS];
 for(int i=gui_draw_order(order)-1;i>=0;--i){
  int wx,wy,ww,wh;gui_window_bounds(order[i],&wx,&wy,&ww,&wh);
  if(x>=wx&&x<wx+ww&&y>=wy&&y<wy+wh)return order[i];
 }
 return 0;
}

/* Opens the selected file (or a new one) in the editor, which edits one file
 * at a time: if it is already open, it just comes to the front. */
static void gui_files_edit(int *window,int create){
 if(gui_window_exists(4)){gui_focus(window,4);return;}
 if(create?gui_editor_open(1,gui_files_path,0):
    gui_editor_open(0,gui_files_path,gui_files_entries[gui_files_selected].name)){
  gui_editor_return_window=2;gui_focus(window,4);
 }
}

/* The open terminal that had the focus last: on this workspace, on another one
 * or, if there is no other, minimized. */
static int gui_recent_terminal(void){
 for(int n=0;n<=TILE_WORKSPACES;++n){
  int ws=n?n:gui_workspace;
  for(int i=gui_stack_counts[ws]-1;i>=0;--i)if(gui_is_terminal(gui_stacks[ws][i]))return gui_stacks[ws][i];
 }
 int best=0;
 for(int i=1;i<GUI_WINDOWS;++i)if(gui_is_terminal(i)&&gui_minimized[i]&&(!best||gui_minimized[i]>gui_minimized[best]))best=i;
 return best;
}

/* Opens another terminal window; a floating one, a little below and right of
 * the last. With every terminal already open, goes to the most recent one and
 * returns 0. */
static int gui_terminal_new(int *window){
 int slot=-1,open=0;
 for(int i=0;i<GUI_TERMINALS;++i){if(gui_terminal_console(i)->open)++open;else if(slot<0)slot=i;}
 if(slot<0){gui_focus(window,gui_recent_terminal());return 0;}
 int id=gui_terminal_ids[slot];
 console_t *t=gui_terminal_console(slot);
 t->open=1;t->started=0;t->command_length=0;t->cwd[0]=0;
 gui_window_positioned[id]=0;gui_window_size_w[id]=0;gui_maximized[id]=0;
 int x,y,w,h;gui_window_bounds(id,&x,&y,&w,&h);
 open%=6;
 x+=open*30;y+=open*30;
 if(x+w>gui_ui_width)x=gui_ui_width-w;
 if(y+h>gui_ui_height-GUI_DOCK_RESERVE)y=GUI_BAR_HEIGHT+4;
 gui_window_pos_x[id]=x;gui_window_pos_y[id]=y;gui_window_positioned[id]=1;
 gui_focus(window,id);
 return 1;
}

/* The dock's terminal icon: a new terminal when one already has the focus
 * or none is open, otherwise the most recent one. */
static void gui_terminal_dock(int *window){
 int recent=gui_is_terminal(*window)?0:gui_recent_terminal();
 if(recent)gui_focus(window,recent);else (void)gui_terminal_new(window);
}

/* Opens what the menu or the dock asked for. */
static void gui_open_target(int *window,int target){
 if(target==1){gui_terminal_dock(window);return;}
 if(gui_is_app(target)&&!gui_app_running(target)&&!gui_app_launch(target))return;
 if(target==2&&!gui_window_exists(2))gui_files_refresh(".");
 gui_focus(window,target);
}

/* Reads the configuration and fits the open windows to it. */
static void gui_config_load(void){
 static char text[GUI_CONFIG_MAX];
 char previous[512];
 uint8_t block[1024];
 uint32_t size=0;
 int found=0,failed=0,was_tiling=gui_config.tiling;
 gui_config_changed=0;
 if(disk_ready){
  scheduler_critical_enter();
  if(ext4_pwd(previous,sizeof(previous))&&ext4_chdir(GUI_CONFIG_DIRECTORY)){
   if(ext4_entry_type(GUI_CONFIG_NAME)==1&&ext4_read_start(GUI_CONFIG_NAME,&size)){
    found=1;
    if(size>sizeof(text))failed=1;
    for(uint32_t offset=0;!failed&&offset<size;offset+=1024){
     if(!ext4_read_block(offset/1024,block)){failed=1;break;}
     for(uint32_t i=0;i<1024&&offset+i<size;++i)text[offset+i]=(char)block[i];
    }
    ext4_read_end();
   }
   (void)ext4_chdir(previous);
  }
  scheduler_critical_leave();
 }
 gui_config_parse(&gui_config,found&&!failed?text:0,size);
 if(failed){gui_config.error_line=1;gui_config.error="arquivo ilegivel ou maior que 8 KiB";}
 if(gui_config.tiling==was_tiling)return;
 for(int i=1;i<GUI_WINDOWS;++i)gui_floating[i]=!gui_config.tiling||i==3;
 for(int ws=1;ws<=TILE_WORKSPACES;++ws)
  for(int i=0;i<gui_stack_counts[ws];++i){
   int window=gui_stacks[ws][i];
   tile_remove(window);
   if(!gui_floating[window])(void)tile_insert(ws,window,0,gui_tile_area(),gui_tile_gap());
  }
}

/* Opens the configuration in the editor; without a file, a new one filled with
 * the initial values, which only reaches the disk if it is saved. */
static void gui_config_edit(int *window){
 if(gui_window_exists(4)){gui_focus(window,4);return;}
 if(!disk_ready)return;
 char previous[512];
 int ok=0,type=0;
 scheduler_critical_enter();
 if(ext4_pwd(previous,sizeof(previous))){
  if(ext4_chdir("/")&&(ext4_entry_type("etc")||ext4_mkdir("etc"))&&ext4_chdir("etc")&&
     (ext4_entry_type("maios")||ext4_mkdir("maios"))&&ext4_chdir("maios")){
   type=ext4_entry_type(GUI_CONFIG_NAME);
   ok=1;
  }
  (void)ext4_chdir(previous);
 }
 scheduler_critical_leave();
 if(ok&&type)ok=gui_editor_open(0,GUI_CONFIG_DIRECTORY,GUI_CONFIG_NAME);
 else if(ok&&gui_editor_open(1,GUI_CONFIG_DIRECTORY,0)){
  const char *name=GUI_CONFIG_NAME;
  size_t i=0;
  for(;name[i];++i)gui_editor_name[i]=name[i];
  gui_editor_name[i]=0;gui_editor_new=0;
  gui_editor_fill(gui_config_default);
  gui_editor_status="CTRL S SALVA E APLICA   ESC VOLTA";
 }
 if(ok){gui_editor_return_window=*window;gui_focus(window,4);}
}

/* exec: one of the desktop's programs, or a command typed in a new terminal. */
static void gui_exec(int *window,const char *text){
 static const struct{const char *name;int target;} programs[]={
  {"arquivos",2},{"sobre",3},{"navegador",5},{"netsurf",6},{"firefox",7}
 };
 if(streq(text,"terminal")){(void)gui_terminal_new(window);return;}
 for(size_t i=0;i<sizeof(programs)/sizeof(programs[0]);++i){
  if(!streq(text,programs[i].name))continue;
  int target=programs[i].target;
  gui_apps_find();
  if((target==6&&!gui_netsurf_available)||(target==7&&!gui_firefox_available))return;
  gui_open_target(window,target);
  return;
 }
 if(!gui_terminal_new(window))return; /* another terminal's command line is not ours */
 size_t length=0;while(text[length])++length;
 maios_linux_console_unread((const uint8_t*)text,length);
 maios_linux_console_unread((const uint8_t*)"\n",1);
}

static void gui_float_resize(int window,int dw,int dh){
 int x,y,w,h;gui_window_bounds(window,&x,&y,&w,&h);
 w+=dw;h+=dh;
 if(w<240)w=240;
 if(h<160)h=160;
 if(w>gui_ui_width)w=gui_ui_width;
 if(h>gui_ui_height-GUI_BAR_HEIGHT)h=gui_ui_height-GUI_BAR_HEIGHT;
 gui_window_size_w[window]=w;gui_window_size_h[window]=h;
 gui_window_pos_x[window]=x;gui_window_pos_y[window]=y;gui_window_positioned[window]=1;
}

static void gui_float_move(int window,int dx,int dy){
 int x,y,w,h;gui_window_bounds(window,&x,&y,&w,&h);
 x+=dx;y+=dy;
 if(x+w>gui_ui_width)x=gui_ui_width-w;
 if(x<0)x=0;
 if(y+28>gui_ui_height)y=gui_ui_height-28;
 if(y<GUI_BAR_HEIGHT)y=GUI_BAR_HEIGHT;
 gui_window_pos_x[window]=x;gui_window_pos_y[window]=y;gui_window_positioned[window]=1;
}

/* The shown window next to this one in a direction, or 0. */
static int gui_neighbor(int window,int direction){
 int order[GUI_WINDOWS],count=gui_draw_order(order),from=-1;
 tile_rect_t rects[GUI_WINDOWS];
 for(int i=0;i<count;++i){
  if(order[i]==window)from=i;
  gui_window_bounds(order[i],&rects[i].x,&rects[i].y,&rects[i].w,&rects[i].h);
 }
 int found=tile_neighbor(rects,count,from,direction);
 return found<0?0:order[found];
}

/* Sends a window to another workspace, and goes along if follow is set. */
static void gui_send(int *window,int target,int ws,int follow){
 if(!target||ws<1||ws>TILE_WORKSPACES||ws==gui_workspace)return;
 gui_hide(window,target);
 gui_place(ws,target);
 if(follow)gui_focus(window,target);
}

/* Runs a shortcut. Returns 0 to leave the desktop. */
static int gui_run_action(const gui_bind_t *bind,int *window,int *menu){
 int target=*window,tiled=tile_workspace(target)&&!gui_maximized[target];
 if(bind->action!=GUI_ACTION_MENU)*menu=0;
 int ws=bind->a;
 if(bind->relative)ws=(gui_workspace-1+bind->a+TILE_WORKSPACES)%TILE_WORKSPACES+1;
 switch(bind->action){
 case GUI_ACTION_EXEC:gui_exec(window,bind->text);return 1;
 case GUI_ACTION_MENU:*menu=!*menu;if(*menu)gui_menu_open();return 1;
 case GUI_ACTION_CONFIG:gui_config_edit(window);return 1;
 case GUI_ACTION_RELOAD:gui_config_load();return 1;
 case GUI_ACTION_EXIT:return 0;
 case GUI_ACTION_WORKSPACE:gui_workspace_show(window,ws);return 1;
 case GUI_ACTION_MINIMIZE:
  if(target)gui_minimize(window,target);else gui_focus(window,gui_last_minimized());
  return 1;
 default:break;
 }
 if(!target)return 1;
 switch(bind->action){
 case GUI_ACTION_CLOSE:gui_close_focused(window);break;
 case GUI_ACTION_FULLSCREEN:gui_maximized[target]^=1;break;
 case GUI_ACTION_SPLIT:(void)tile_toggle_split(target);break;
 case GUI_ACTION_FLOAT:
  if(!gui_config.tiling)break;
  gui_maximized[target]=0;gui_floating[target]^=1;
  if(gui_floating[target])tile_remove(target);
  else (void)tile_insert(gui_workspace,target,gui_last_tiled(gui_workspace),gui_tile_area(),gui_tile_gap());
  break;
 case GUI_ACTION_FOCUS:{
  int next=gui_neighbor(target,bind->a);
  if(next)gui_focus(window,next);
  break;
 }
 case GUI_ACTION_MOVE:
  if(tiled)tile_swap(target,gui_neighbor(target,bind->a));
  else if(!gui_maximized[target])
   gui_float_move(target,bind->a==TILE_LEFT?-40:bind->a==TILE_RIGHT?40:0,bind->a==TILE_UP?-40:bind->a==TILE_DOWN?40:0);
  break;
 case GUI_ACTION_RESIZE:
  if(tiled){
   if(bind->a)(void)tile_grow(target,1,bind->a,gui_tile_area(),gui_tile_gap());
   if(bind->b)(void)tile_grow(target,0,bind->b,gui_tile_area(),gui_tile_gap());
  }else if(!gui_maximized[target])gui_float_resize(target,bind->a,bind->b);
  break;
 case GUI_ACTION_CYCLE:{
  int next=target;
  do next=next+1<GUI_WINDOWS?next+1:1;while(!gui_window_shown(next));
  gui_focus(window,next);
  break;
 }
 case GUI_ACTION_TO_WORKSPACE:gui_send(window,target,ws,1);break;
 case GUI_ACTION_TO_WORKSPACE_SILENT:gui_send(window,target,ws,0);break;
 default:break;
 }
 return 1;
}

/* Starts moving (button 1) or resizing (button 2) a window with the mouse. A
 * resize takes the edges nearest to the pointer. */
static void gui_drag_start(int window,int button,int x,int y){
 int wx,wy,ww,wh;
 if(!window||gui_maximized[window])return;
 gui_window_bounds(window,&wx,&wy,&ww,&wh);
 gui_drag_window=window;gui_drag_button=button;gui_drag_last_x=x;gui_drag_last_y=y;
 gui_drag_side_x=x>=wx+ww/2;gui_drag_side_y=y>=wy+wh/2;
 gui_resizing=button==2;
}

/* A click on the text of a window starts a selection there. */
static void gui_select_start(int window,int x,int y){
 if(gui_is_terminal(window))(void)gui_terminal_select_start();
 else if(window==4)(void)gui_editor_select_start(x,y);
 else if(window==5)(void)gui_browser_select_start(x,y);
}

/* Takes the selection to the pointer: when it moves and, so that holding it
 * beyond the text scrolls, every few ticks. Returns 1 to redraw it all. */
static int gui_select_update(void){
 static int last_x,last_y;
 static uint64_t next;
 int moved=last_x!=gui_mouse_x||last_y!=gui_mouse_y;
 if(!moved&&(gui_mouse_buttons&1)&&scheduler_ticks()<next)return 0;
 last_x=gui_mouse_x;last_y=gui_mouse_y;next=scheduler_ticks()+5;
 int x=gui_logical(last_x),y=gui_logical(last_y);
 int redraw=gui_editor_select_update(x,y);
 redraw|=gui_browser_select_update(x,y);
 (void)gui_terminal_select_update();
 return redraw;
}

int gui_pointer_free(void){
 int x=gui_logical(gui_mouse_x),y=gui_logical(gui_mouse_y);
 return gui_desktop_active&&!gui_menu_shown&&!gui_drag_window&&!keyboard_mod_down()&&y>=GUI_BAR_HEIGHT&&gui_dock_hit(0,x,y)<0;
}

/* Follows the pointer; returns 1 when the screen has to be redrawn. A tile
 * being moved trades places with the one under the pointer on release. */
static int gui_drag_update(void){
 int window=gui_drag_window,x=gui_logical(gui_mouse_x),y=gui_logical(gui_mouse_y);
 if(!window)return 0;
 if(!(gui_mouse_buttons&gui_drag_button)||!gui_window_shown(window)){
  int target=gui_window_at(x,y),redraw=gui_resizing;
  if(!gui_resizing&&target!=window&&tile_workspace(window)&&tile_workspace(target)){tile_swap(window,target);redraw=1;}
  gui_drag_window=0;gui_resizing=0;
  return redraw;
 }
 int dx=x-gui_drag_last_x,dy=y-gui_drag_last_y;
 if(!dx&&!dy)return 0;
 gui_drag_last_x=x;gui_drag_last_y=y;
 if(tile_workspace(window)){
  if(!gui_resizing)return 0;
  if(dx)(void)tile_move_split(window,1,gui_drag_side_x,dx,gui_tile_area(),gui_tile_gap());
  if(dy)(void)tile_move_split(window,0,gui_drag_side_y,dy,gui_tile_area(),gui_tile_gap());
 }else if(gui_resizing)gui_float_resize(window,dx,dy);
 else gui_float_move(window,dx,dy);
 return 1;
}

void gui_draw(int menu,int window){
 gui_menu_shown=menu;
 int offscreen=gui_offscreen_begin();
 gui_draw_scene(menu,window);
 if(offscreen)gui_offscreen_end(0,(int)gui_height);
}

/* On an empty workspace, the shortcuts to get started. */
static void gui_hints_draw(void){
 static const struct{int action;const char *text,*label;} hints[]={
  {GUI_ACTION_EXEC,"terminal","Abrir um terminal"},{GUI_ACTION_MENU,0,"Menu de aplicativos"},
  {GUI_ACTION_CLOSE,0,"Fechar a janela"},{GUI_ACTION_WORKSPACE,0,"Mudar de \341rea de trabalho"},
  {GUI_ACTION_CONFIG,0,"Ver e mudar os atalhos"}
 };
 enum { COUNT = sizeof(hints)/sizeof(hints[0]), WIDTH = 420, ROW = 30 };
 char keys[COUNT][40];
 int rows=0,labels[COUNT];
 for(int i=0;i<COUNT;++i)
  if(gui_config_keys(&gui_config,hints[i].action,hints[i].text,keys[rows],sizeof(keys[rows])))labels[rows++]=i;
 if(!rows)return;
 int x=gui_ui_width/2-WIDTH/2,y=gui_ui_height/2-rows*ROW/2-20;
 theme_fill(x,y,WIDTH,rows*ROW+24,14,THEME_PANEL,150);
 for(int i=0;i<rows;++i){
  theme_text(x+24,y+17+i*ROW,keys[i],14,0xffb08f);
  theme_text(x+196,y+17+i*ROW,hints[labels[i]].label,14,0xf2f0f4);
 }
}

/* First line of the configuration that was refused, until it is fixed. */
static void gui_config_error_draw(void){
 if(!gui_config.error_line)return;
 char text[128],digits[8];
 size_t used=0;
 int line=gui_config.error_line,n=0;
 for(const char *p=GUI_CONFIG_NAME ", linha ";*p;++p)text[used++]=*p;
 do{digits[n++]=(char)('0'+line%10);line/=10;}while(line);
 while(n)text[used++]=digits[--n];
 text[used++]=':';text[used++]=' ';
 for(const char *p=gui_config.error;*p&&used<sizeof(text)-1;++p)text[used++]=*p;
 text[used]=0;
 int w=theme_text_width(text,14)+32,x=(gui_ui_width-w)/2;
 theme_fill(x,GUI_BAR_HEIGHT+6,w,28,9,THEME_DANGER,256);
 theme_text(x+16,GUI_BAR_HEIGHT+11,text,14,0xffffff);
}

/* Why NetSurf or Firefox did not open, until the next key or click. */
static void gui_app_error_draw(void){
 if(!gui_app_error)return;
 int w=theme_text_width(gui_app_error,14)+32,x=(gui_ui_width-w)/2;
 theme_fill(x,GUI_BAR_HEIGHT+6,w,28,9,THEME_DANGER,256);
 theme_text(x+16,GUI_BAR_HEIGHT+11,gui_app_error,14,0xffffff);
}

static void gui_draw_scene(int menu,int window){
 gui_theme();
 theme_wallpaper(0,GUI_BAR_HEIGHT,gui_ui_width,gui_ui_height-GUI_BAR_HEIGHT);
 int order[GUI_WINDOWS],count=gui_draw_order(order);
 if(!count&&gui_config.tiling&&!menu)gui_hints_draw();
 for(int i=0;i<count;++i){
  int shown=order[i];
  int wx,wy,ww,wh;gui_window_bounds(shown,&wx,&wy,&ww,&wh);
  gui_window(wx,wy,ww,wh,gui_window_title(shown),shown,shown==window);
  /* A tile can be smaller than what is in it. */
  theme_clip(wx,wy,ww,wh);
  int header=gui_window_header(shown);
  gui_content_bounds(shown,&wx,&wy,&ww,&wh);
  if(gui_is_terminal(shown)){
   gui_terminal_painting=1;
   gui_terminal_paint(shown);
   gui_terminal_painting=0;
  }
  else if(gui_is_app(shown))gui_app_paint(shown,wx,wy+33,ww,wh-33);
  else if(shown==2)gui_files_draw(wx,wy,ww,wh,header);
  else if(shown==4)gui_editor_draw(wx,wy,ww,wh);
  else if(shown==5)gui_browser_draw(wx,wy,ww,wh);
  else gui_about_draw(wx,wy,ww);
  theme_clip_none();
 }
 gui_panel_background(0,gui_ui_width);
 gui_panel_button(8,122,THEME_ICON_GRID,"Iniciar",menu?THEME_ACCENT_DARK:THEME_ACCENT);
 int right;(void)gui_taskbar_workspaces(1,0,0,&right);
 gui_taskbar_minimized(1,0,0);
 gui_clock_draw();
 gui_dock_draw(window);
 gui_config_error_draw();
 gui_app_error_draw();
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
 gui_desktop_active=1;console_shared=1;
 gui_mouse_x=(int)gui_width/2;gui_mouse_y=(int)gui_height/2;gui_mouse_init();gui_theme();gui_config_load();int menu=0,window=0,old_buttons=0;uint64_t redraw_next=0;gui_menu_open();gui_draw(menu,window);
 int dock_key=-1;uint64_t dock_next=0;
 int old_x=gui_mouse_x,old_y=gui_mouse_y;
 while(local_session_active){
  int click=gui_mouse_poll();
  gui_programs_poll();
  console_paste_pump();
  for(int ended;(ended=gui_app_ended());){
   if(gui_window_exists(ended)){gui_minimized[ended]=0;gui_hide(&window,ended);}
   gui_cursor_restore();gui_draw(menu,window);
  }
  /* Output of the programs: the cells that changed or, when something covers
   * them, all the windows, a few times per second. */
  if(gui_terminals_refresh()|gui_apps_refresh()){
   if(scheduler_ticks()>=redraw_next){redraw_next=scheduler_ticks()+10;gui_cursor_restore();gui_draw(menu,window);}
  }
  if(gui_drag_update()){gui_cursor_restore();gui_draw(menu,window);old_x=gui_mouse_x;old_y=gui_mouse_y;}
  if(gui_select_update()){gui_cursor_restore();gui_draw(menu,window);old_x=gui_mouse_x;old_y=gui_mouse_y;}
  int right_click=(gui_mouse_buttons&2)&&!(old_buttons&2);
  old_buttons=gui_mouse_buttons;
  /* MOD + left button moves the window under the pointer, right resizes it. */
  if((click||right_click)&&!menu&&!gui_drag_window&&keyboard_mod_down()){
   int x=gui_logical(gui_mouse_x),y=gui_logical(gui_mouse_y),hit=y<GUI_BAR_HEIGHT?0:gui_window_at(x,y);
   if(hit){
    gui_focus(&window,hit);gui_drag_start(hit,click?1:2,x,y);
    gui_cursor_restore();gui_draw(menu,window);click=0;
   }
  }
  if(click){
   gui_app_error=0;
   int x=gui_logical(gui_mouse_x),y=gui_logical(gui_mouse_y),wx=0,wy=0,ww=0,wh=0;
   int menu_row=y-(GUI_BAR_HEIGHT+4+GUI_MENU_FIRST_ROW);
   int in_menu=menu&&x>=8&&x<228&&menu_row>=0&&menu_row<gui_menu_count()*35;
   int dock_target=in_menu||menu?-1:gui_dock_hit(window,x,y);
   int bar_target=in_menu||y>=GUI_BAR_HEIGHT?0:gui_taskbar_minimized(0,x,y);
   int bar_end,bar_workspace=in_menu||y>=GUI_BAR_HEIGHT?0:gui_taskbar_workspaces(0,x,y,&bar_end);
   /* A click on a window behind the focused one brings it to the front and
      also acts on what was clicked, such as its close button. */
   if(!in_menu&&dock_target<0&&!bar_target){
    int hit=gui_window_at(x,y);
    if(hit&&hit!=window)gui_focus(&window,hit);
   }
   if(window)gui_window_bounds(window,&wx,&wy,&ww,&wh);
   int title=window&&gui_window_header(window)&&y>=wy&&y<wy+28&&x>=wx&&x<wx+ww;
   int cx=0,cy=0,cw=0,ch=0;
   if(window)gui_content_bounds(window,&cx,&cy,&cw,&ch);
   int sidebar=window==2&&gui_files_sidebar(cw);
   if(window==2&&!sidebar){cx-=GUI_FILES_SIDEBAR;cw+=GUI_FILES_SIDEBAR;}
   if(in_menu){
    gui_menu_selection=menu_row/35;
    int target=gui_menu_window(gui_menu_selection);
    menu=0;
    if(target==1)(void)gui_terminal_new(&window);
    else if(target)gui_open_target(&window,target);
    else gui_close_focused(&window); /* "Fechar janela" */
   }
   else if(bar_workspace){menu=0;gui_workspace_show(&window,bar_workspace);}
   else if(bar_target){menu=0;gui_focus(&window,bar_target);}
   else if(dock_target>=0){
    if(dock_target!=window||dock_target==1)gui_open_target(&window,dock_target);
   }
   else if(title&&x>=wx+ww-30){gui_close_focused(&window);menu=0;}
   else if(title&&x>=wx+ww-58)gui_maximized[window]^=1;
   else if(title&&x>=wx+ww-86){menu=0;gui_minimize(&window,window);}
   else if(title){if(x>=wx+8)gui_drag_start(window,1,x,y);}
   else if(window==5&&!menu&&
           x>=cx+cw-GUI_BROWSER_SLASH_RIGHT&&x<cx+cw-GUI_BROWSER_SLASH_RIGHT+GUI_BROWSER_SLASH_WIDTH&&
           y>=cy+GUI_BROWSER_SLASH_Y&&y<cy+GUI_BROWSER_SLASH_Y+GUI_BROWSER_SLASH_HEIGHT){
    gui_browser_key('/');
   }
   else if(!menu&&window&&x>=wx&&x<wx+ww&&y>=wy&&y<wy+wh&&window!=2)gui_select_start(window,x,y);
   else if(sidebar&&x>=cx+4&&x<cx+129&&y>=cy+62&&y<cy+93){gui_files_refresh("/");}
   else if(sidebar&&x>=cx+4&&x<cx+129&&y>=cy+93&&y<cy+123){gui_files_refresh("..");}
   else if(window==2&&x>=cx+135&&x<cx+cw-13&&y>=cy+70&&y<cy+70+gui_files_rows(ch)*27){int index=gui_files_scroll+(y-cy-70)/27;if(index<gui_files_count){if(index==gui_files_selected){if(gui_files_entries[index].directory)gui_files_open_selected();else gui_files_edit(&window,0);}else gui_files_selected=index;}}
   else if(y<GUI_BAR_HEIGHT&&x<140){menu=!menu;if(menu)gui_menu_open();}
   gui_cursor_restore();gui_draw(menu,window);old_x=gui_mouse_x;old_y=gui_mouse_y;
  }
  if(old_x!=gui_mouse_x||old_y!=gui_mouse_y){
   gui_cursor_restore();old_x=gui_mouse_x;old_y=gui_mouse_y;
   int hover=gui_config.tiling&&gui_config.follow_mouse&&!menu&&!gui_mouse_buttons&&!gui_drag_window?
             gui_window_at(gui_logical(old_x),gui_logical(old_y)):0;
   if(hover&&hover!=window){gui_focus(&window,hover);gui_draw(menu,window);}
   else gui_cursor_draw();
   /* Dock magnification follows the pointer, at most every other tick. */
   int key=gui_dock_hover_key(window);
   if(key!=dock_key&&scheduler_ticks()>=dock_next){
    dock_key=key;dock_next=scheduler_ticks()+2;
    if(!gui_drag_window)gui_dock_refresh(menu,window);
   }
  }else if(dock_key!=gui_dock_hover_key(window)&&scheduler_ticks()>=dock_next){
   dock_key=gui_dock_hover_key(window);dock_next=scheduler_ticks()+2;
   if(!gui_drag_window)gui_dock_refresh(menu,window);
  }
  if ((scheduler_ticks() % 100) == 0) { gui_cursor_restore(); gui_clock_draw(); gui_cursor_draw(); }
  if(keyboard_unread_waiting()||((inb(0x64)&1)&&!(inb(0x64)&0x20))){
   char key=read_desktop_key();
   if(!key)continue;
   if(gui_app_error){gui_app_error=0;gui_cursor_restore();gui_draw(menu,window);}
   if((uint8_t)key==KEY_COPY||(uint8_t)key==KEY_PASTE){
    if(menu)continue;
    if(window==4||window==5)key=(uint8_t)key==KEY_COPY?3:22;
    else if(!gui_terminal_active)continue;
    else{
     if((uint8_t)key==KEY_COPY)gui_terminal_copy();
     else if(console->program)console_paste_start(console);
     else if(!pacman_job_owns(gui_terminal_current))gui_terminal_paste();
     continue;
    }
   }
   if((uint8_t)key==0x90){
    const gui_bind_t *bind=gui_config_find(&gui_config,keyboard_shortcut_mods,keyboard_shortcut_key);
    if(!bind)continue;
    if(!gui_run_action(bind,&window,&menu))break;
    gui_cursor_restore();gui_draw(menu,window);
    continue;
   }
   if(!menu&&gui_browser_focused&&((uint8_t)key<0x8b||(uint8_t)key>0x8d)){
    if((uint8_t)key==0x8f){gui_maximized[window]^=1;gui_cursor_restore();gui_draw(menu,window);}
    else gui_app_key(window,(uint8_t)key);
    continue;
   }
   if(!menu&&gui_terminal_active&&console->program&&((uint8_t)key<0x8b||(uint8_t)key>0x90)){
    if(key==3)console_paste_stop(console);
    console_program_key(console,(uint8_t)key);
    continue;
   }
   if((uint8_t)key==0x8b && window){gui_maximized[window]^=1;gui_cursor_restore();gui_draw(menu,window);continue;}
   if((uint8_t)key==0x8c && (window||gui_last_minimized())){
    /* F3 minimizes the focused window; with none, restores the last one. */
    if(window)gui_minimize(&window,window);else gui_focus(&window,gui_last_minimized());
    menu=0;gui_cursor_restore();gui_draw(menu,window);
   }
   else if((uint8_t)key==0x8d && gui_terminal_active){(void)gui_terminal_new(&window);gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x1b && menu){menu=0;gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x1b && !window && gui_last_minimized()){gui_focus(&window,gui_last_minimized());gui_cursor_restore();gui_draw(menu,window);}
   else if((uint8_t)key==0x1b){if(window){gui_close_focused(&window);gui_cursor_restore();gui_draw(menu,window);}else break;}
   else if(menu&&((uint8_t)key==0x80||(uint8_t)key==0x81)){
    gui_menu_selection=(gui_menu_selection+((uint8_t)key==0x80?gui_menu_count()-1:1))%gui_menu_count();
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(menu&&key=='\n'){
    int target=gui_menu_window(gui_menu_selection);
    menu=0;
    if(target==1)(void)gui_terminal_new(&window);
    else if(target)gui_open_target(&window,target);
    else gui_close_focused(&window);
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(window==5&&!menu){
    if(key=='\n'){
     gui_browser_status="Carregando...";
     gui_cursor_restore();gui_draw(menu,window);
     gui_browser_fetch();
    }else gui_browser_key(key);
   }
   else if(window==4&&!menu){gui_editor_key(key);if(gui_config_changed)gui_config_load();gui_cursor_restore();gui_draw(menu,window);}
   else if(window==2&&!menu){
    if((uint8_t)key==0x80)gui_files_select(-1);
    else if((uint8_t)key==0x81)gui_files_select(1);
    else if(key=='\n'){if(gui_files_count&&gui_files_entries[gui_files_selected].directory)gui_files_open_selected();else if(gui_files_count)gui_files_edit(&window,0);}
    else if((uint8_t)key==0x8d)gui_files_edit(&window,1);
    else if(key=='\b')gui_files_refresh("..");
    gui_cursor_restore();gui_draw(menu,window);
   }
   else if(gui_terminal_active&&pacman_job_owns(gui_terminal_current)){
    if(key==3)pacman_job_interrupt();
   }
   else if(gui_terminal_active){
    if(key=='\n'){
     put_char('\n');console->command[console->command_length]=0;
     gui_history_add();
     if(streq(console->command,"edit")||starts_with(console->command,"edit ")){
      const char *arg=console->command+4;while(*arg==' ')++arg;
      char resolved[512],previous[512],name[64];int ok=0;
      if(!*arg)print("Uso: edit ARQUIVO\n");
      else if(gui_window_exists(4))print("Restaure ou feche o editor aberto.\n");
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
      gui_terminal_done(gui_terminal_current);
      if(ok){gui_editor_return_window=window;gui_focus(&window,4);gui_cursor_restore();gui_draw(menu,window);}
     }else {execute_command(console->command);if(local_session_active&&!pacman_job_owns(gui_terminal_current)&&!console->program){gui_terminal_done(gui_terminal_current);}}
     console->command_length=0;
    }
    else if(key=='\t'){
     size_t first=0;while(first<console->command_length&&console->command[first]!=' ')++first;
     console->command_length=first<console->command_length?autocomplete_argument(console->command,console->command_length):autocomplete_command(console->command,console->command_length);
    }
    else if(key=='\b'&&console->command_length){--console->command_length;put_char('\b');}
    else if((uint8_t)key==0x80||(uint8_t)key==0x81)gui_history_move((uint8_t)key==0x80?-1:1);
    else if((uint8_t)key>=0x20&&(uint8_t)key<0x7f&&console->command_length<sizeof(console->command)-1){console->command[console->command_length++]=key;put_char(key);}
   }else if(key=='\n'&&!menu){
    menu=1;gui_menu_open();
   }
   if(!gui_terminal_active){gui_cursor_restore();gui_draw(menu,window);}
  }
  if(serial_console_ready&&(inb(0x3FD)&1)){if(inb(0x3F8)==27)break;}
  pacman_job_drain();
  kernel_lock_wait_interrupt();
 }
 pacman_job_detach();
 gui_terminal_active=0;for(int i=0;i<GUI_WINDOWS;++i)gui_minimized[i]=gui_maximized[i]=0;
 for(int ws=0;ws<=TILE_WORKSPACES;++ws)gui_stack_counts[ws]=0;
 tile_reset();gui_workspace=1;gui_drag_window=gui_resizing=0;
 gui_apps_quit();
 for(int i=0;i<GUI_TERMINALS;++i)if(gui_terminal_console(i)->open)gui_terminal_close(i);
 gui_terminal_current=-1;gui_browser_focused=0;gui_app_error=0;gui_menu_shown=0;
 (void)console_select(&consoles[0]);
 if(!local_session_active){
  clipboard_clear();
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
