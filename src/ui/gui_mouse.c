/* Mouse PS/2 e VMware (QEMU vmport), e eventos enviados ao navegador. */
#include "console.h"
#include "gui.h"
#include "io.h"
#include "klock.h"
#include "scheduler.h"

int gui_mouse_x, gui_mouse_y, gui_mouse_buttons;
static uint8_t gui_mouse_packet[4], gui_mouse_packet_pos;
static uint8_t gui_mouse_packet_size = 3; /* 4 when the IntelliMouse wheel is on */
static int gui_vmmouse; /* absolute pointer through the VMware backdoor (QEMU vmport) */
int gui_mouse_available;

static int gui_ps2_write_ready(void){
 for(unsigned int i=0;i<1000000;++i)if(!(inb(0x64)&2))return 1;
 return 0;
}

static int gui_ps2_read(uint8_t *value,int auxiliary){
 for(unsigned int i=0;i<1000000;++i){uint8_t status=inb(0x64);if((status&1)&&!!(status&0x20)==auxiliary){*value=inb(0x60);return 1;}}
 return 0;
}

static int gui_mouse_command(uint8_t command){
 uint8_t response;
 for(int attempt=0;attempt<3;++attempt){
  if(!gui_ps2_write_ready())return 0;
  outb(0x64,0xd4);
  if(!gui_ps2_write_ready())return 0;
  outb(0x60,command);
  if(!gui_ps2_read(&response,1))return 0;
  if(response==0xfa)return 1;
  if(response!=0xfe)return 0;
 }
 return 0;
}

/* VMware backdoor: QEMU's default PC machine provides it (vmport). */
static void gui_vmware_backdoor(uint32_t command, uint32_t argument, uint32_t out[4]){
 uint32_t a=0x564d5868u,b=argument,c=command,d=0x5658u;
 __asm__ volatile("inl %%dx, %%eax" : "+a"(a), "+b"(b), "+c"(c), "+d"(d) : : "memory");
 out[0]=a;out[1]=b;out[2]=c;out[3]=d;
}

enum {
 VMMOUSE_GETVERSION=10, VMMOUSE_DATA=39, VMMOUSE_STATUS=40, VMMOUSE_COMMAND=41,
 VMMOUSE_READ_ID=0x45414552u, VMMOUSE_REQUEST_ABSOLUTE=0x53424152u,
 VMMOUSE_VERSION_ID=0x3442554au, VMMOUSE_ERROR=0xffff0000u
};

/* Absolute coordinates follow the host cursor: no drift, no pointer grab. */
static int gui_vmmouse_init(void){
 uint32_t r[4];
 gui_vmware_backdoor(VMMOUSE_GETVERSION,~0u,r);
 if(r[1]!=0x564d5868u)return 0;
 gui_vmware_backdoor(VMMOUSE_COMMAND,VMMOUSE_READ_ID,r);
 unsigned int tries=0;
 do gui_vmware_backdoor(VMMOUSE_STATUS,0,r);
 while(r[0]!=VMMOUSE_ERROR&&!(r[0]&0xffffu)&&++tries<100000);
 if(r[0]==VMMOUSE_ERROR||!(r[0]&0xffffu))return 0;
 gui_vmware_backdoor(VMMOUSE_DATA,1,r);
 if(r[0]!=VMMOUSE_VERSION_ID)return 0;
 gui_vmware_backdoor(VMMOUSE_COMMAND,VMMOUSE_REQUEST_ABSOLUTE,r);
 return 1;
}

void gui_mouse_init(void){
 uint8_t cfg;
 gui_mouse_available=0;gui_mouse_packet_pos=0;gui_mouse_buttons=0;gui_mouse_packet_size=3;
 if(!gui_ps2_write_ready())return;
 outb(0x64,0xad); /* Pause keyboard bytes while reading the controller config. */
 if(!gui_ps2_write_ready())goto enable_keyboard;
 for(unsigned int i=0;i<32&&(inb(0x64)&1);++i)(void)inb(0x60);
 outb(0x64,0xa8);
 if(!gui_ps2_write_ready())goto enable_keyboard;
 outb(0x64,0x20);
 if(!gui_ps2_read(&cfg,0))goto enable_keyboard;
 cfg=(uint8_t)((cfg|2)&~0x20);
 if(!gui_ps2_write_ready())goto enable_keyboard;
 outb(0x64,0x60);
 if(!gui_ps2_write_ready())goto enable_keyboard;
 outb(0x60,cfg);
 gui_mouse_available=gui_mouse_command(0xf6);
 if(gui_mouse_available){
  /* IntelliMouse knock (sample rates 200, 100, 80) turns on 4-byte wheel packets. */
  uint8_t id=0;
  if(gui_mouse_command(0xf3)&&gui_mouse_command(200)&&gui_mouse_command(0xf3)&&
     gui_mouse_command(100)&&gui_mouse_command(0xf3)&&gui_mouse_command(80)&&
     gui_mouse_command(0xf2)&&gui_ps2_read(&id,1)&&id==3)gui_mouse_packet_size=4;
  (void)(gui_mouse_command(0xf3)&&gui_mouse_command(100));
  gui_mouse_available=gui_mouse_command(0xf4);
 }
enable_keyboard:
 if(gui_ps2_write_ready())outb(0x64,0xae);
 /* PS/2 keeps delivering (empty) packets; vmmouse supplies position and buttons. */
 if(!gui_vmmouse)gui_vmmouse=gui_vmmouse_init();
 if(gui_vmmouse)gui_mouse_available=1;
}

/* Applies a new pointer state (already stored in gui_mouse_x/y/buttons) and
 * forwards it to the browser view when one is active. */
static void gui_mouse_apply(int old_buttons,int old_x,int old_y,int wheel,
                            int *clicked,int *cursor_moved){
 if(gui_mouse_x<0)gui_mouse_x=0;
 if(gui_mouse_y<0)gui_mouse_y=0;
 if(gui_mouse_x>=(int)gui_width)gui_mouse_x=gui_width-1;
 if(gui_mouse_y>=(int)gui_height)gui_mouse_y=gui_height-1;
 if(old_x!=gui_mouse_x||old_y!=gui_mouse_y)*cursor_moved=1;
 if((gui_mouse_buttons&1)&&!(old_buttons&1))*clicked=1;
 if(!gui_netsurf_active)return;
 int view_width,view_height;
 gui_netsurf_view_size(&view_width,&view_height);
 int view_y=gui_mouse_y-gui_bar_physical();
 int in_view=gui_mouse_x<view_width&&view_y>=0&&view_y<view_height;
 /* Taskbar buttons are laid out in logical units. */
 int bar_x=gui_logical(gui_mouse_x),on_bar=gui_logical(gui_mouse_y)<GUI_BAR_HEIGHT;
 int on_close_button=on_bar&&bar_x>=8&&bar_x<130;
 int on_max_button=on_bar&&bar_x>=gui_ui_width-230&&bar_x<gui_ui_width-88;
 int x=in_view?gui_mouse_x*(int)gui_browser_frame_width/view_width:-1;
 int y=in_view?view_y*(int)gui_browser_frame_height/view_height:-1;
 if(in_view&&(x!=gui_netsurf_x||y!=gui_netsurf_y)){
  gui_netsurf_mouse_push(MAIOS_DISPLAY_POINTER,x,y,0,0);
  gui_netsurf_x=x;gui_netsurf_y=y;
 }
 uint8_t changed=(uint8_t)(old_buttons^gui_mouse_buttons);
 if(on_close_button&&(changed&1u)&&(gui_mouse_buttons&1u)){
  gui_netsurf_mouse_push(MAIOS_DISPLAY_QUIT,x,y,0,0);
 }else if(on_max_button&&(changed&1u)&&(gui_mouse_buttons&1u)){
  gui_netsurf_set_maximized(!gui_netsurf_maximized);
 }else if(in_view){
  for(int bit=0;bit<3;++bit)if(changed&(1u<<bit))
   gui_netsurf_mouse_push(MAIOS_DISPLAY_BUTTON,x,y,bit==0?1:bit==1?2:4,
                          (gui_mouse_buttons&(1u<<bit))!=0);
  if(wheel)gui_netsurf_mouse_push(MAIOS_DISPLAY_AXIS,x,y,(uint32_t)wheel,0);
 }
}

static void gui_vmmouse_poll(int *clicked,int *cursor_moved){
 for(unsigned int packets=0;packets<64;++packets){
  uint32_t r[4];
  gui_vmware_backdoor(VMMOUSE_STATUS,0,r);
  if(r[0]==VMMOUSE_ERROR){gui_vmmouse=0;return;} /* host reset the device */
  if((r[0]&0xffffu)<4)return;
  gui_vmware_backdoor(VMMOUSE_DATA,4,r);
  int old=gui_mouse_buttons,old_x=gui_mouse_x,old_y=gui_mouse_y;
  gui_mouse_x=(int)((uint64_t)(r[1]&0xffffu)*gui_width/65536u);
  gui_mouse_y=(int)((uint64_t)(r[2]&0xffffu)*gui_height/65536u);
  gui_mouse_buttons=((r[0]&0x20u)?1:0)|((r[0]&0x10u)?2:0)|((r[0]&0x08u)?4:0);
  gui_mouse_apply(old,old_x,old_y,(int)(int8_t)(uint8_t)r[3],clicked,cursor_moved);
 }
}

int gui_mouse_poll(void){
 int clicked=0,cursor_moved=0;
 while(inb(0x64)&1){
  uint8_t status=inb(0x64);if(!(status&0x20))break;
  uint8_t v=inb(0x60);
  if(!gui_mouse_packet_pos&&!(v&8))continue;
  gui_mouse_packet[gui_mouse_packet_pos++]=v;
  if(gui_mouse_packet_pos<gui_mouse_packet_size)continue;
  gui_mouse_packet_pos=0;
  if(gui_vmmouse)continue; /* QEMU's placeholder packets: the backdoor has the data */
  uint8_t flags=gui_mouse_packet[0];
  int old=gui_mouse_buttons,old_x=gui_mouse_x,old_y=gui_mouse_y;gui_mouse_buttons=flags&7;
  if(!(flags&0xc0)){
   int dx=(int)gui_mouse_packet[1]-(flags&0x10?256:0);
   int dy=(int)gui_mouse_packet[2]-(flags&0x20?256:0);
   int gain=(int)((gui_width+1023u)/1024u);
   if(gain<1)gain=1;
   if(gain>3)gain=3;
   /* Mild acceleration: fast swipes cross the screen, slow moves stay precise. */
   int speed=(dx<0?-dx:dx)+(dy<0?-dy:dy);
   if(speed>12)gain*=2;
   gui_mouse_x+=dx*gain;gui_mouse_y-=dy*gain;
  }
  int wheel=gui_mouse_packet_size==4?(int)(int8_t)gui_mouse_packet[3]:0;
  gui_mouse_apply(old,old_x,old_y,wheel,&clicked,&cursor_moved);
 }
 if(gui_vmmouse)gui_vmmouse_poll(&clicked,&cursor_moved);
 if(cursor_moved&&gui_netsurf_active){gui_cursor_restore();gui_cursor_draw();}
 return clicked;
}

/* Long kernel commands (pacman, curl, git) run inside the desktop loop, so
 * nothing else would draw until they return. Their loops call this: at most
 * once per tick it moves the pointer and refreshes the clock, so the system
 * does not look frozen. Clicks are dropped while the command runs. */
void maios_busy_pump(void)
{
    static uint64_t last_tick, last_second;
    if (pacman_job_current()) { kernel_lock_yield_if_contended(); return; }
    if (!gui_desktop_active || !gui_fb || gui_netsurf_active || task_current_id() != 0) return;
    uint64_t now = scheduler_ticks();
    if (now == last_tick) return;
    last_tick = now;
    if (gui_mouse_available) {
        int old_x = gui_mouse_x, old_y = gui_mouse_y;
        (void)gui_mouse_poll();
        if (gui_mouse_x != old_x || gui_mouse_y != old_y) { gui_cursor_restore(); gui_cursor_draw(); }
    }
    if (now / 100u != last_second) {
        last_second = now / 100u;
        gui_cursor_restore(); gui_clock_draw(); gui_cursor_draw();
    }
}

void maios_gui_poll_mouse(void)
{
 if(gui_netsurf_active&&task_current_id()==0&&gui_mouse_available)
  (void)gui_mouse_poll();
}
