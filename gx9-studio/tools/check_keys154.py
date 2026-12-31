from pathlib import Path as P
s=P('src/gx9_ldr.c').read_text()
a=s.index('    static u32 shortcut;');b=s.index('    if (g_hud_native_modal) {',a)
c=s.index('        if(!disp_hold_scans && !disp_combo_fired)shortcut');d=s.index('    if (replay_scans)',c)
e=s.index('static u8 gx9_detect_qmenu_uc(u32 fb)\n{')
f=s.index('static void gx9_paint_custom_hud_target_locked(u32 target_fb)',e)
qfn=s[e:f].replace('u32 fb','uintptr_t fb')
P('out/keytest.c').write_text('''#define GX9_HOST_TEST 1
#include "gx9_ui.h"
#include "gx9_live.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define HOLD_SCANS 5
#define EV_OPEN_CTRL 1
#define EV_OPEN_PEEK 2
#define EV_OPEN_DUAL 3
static gx9_ui_state_t g_ui;
static struct {int active;}g_ctrl;
static struct {int open;}g_ldr;
static u32 lcd[480][864];
static struct {u32 w,h,dst_w,dst_h,dst_oy,dst_ox,stride_b;}g_disp_cur={864,480,864,480,0,0,3456};
static u32 g_hud_qmenu_tick,g_hud_qmenu_req,g_hud_native_modal,g_hud_modal_clear_streak;
static u32 prev_raw,g_peek_from_lv,wait_release,wait_release_scans,disp_hold_scans,disp_combo_fired,replay_bits,replay_scans,ev,clk,last_v;
#define sys_ticks() clk
#define gx9_st_plain_liveview() 1
#define q_push(x) ev=(x)
#undef GX9_OSD0
#undef GX9_OSD1
#undef GX9_OSD_UNCACHED_BIT
#define GX9_OSD0 ((uintptr_t)lcd)
#define GX9_OSD1 1
#define GX9_OSD_UNCACHED_BIT 0
void feed(u32 raw){
 u32 v=raw,*held_p=&v,*rel_p=&v,*pres_p=&v,*rep_p=&v;
'''+s[a:b]+''' if(!g_hud_native_modal){
'''+s[c:d]+'''prev_raw=raw;last_v=v;}
'''+qfn+'''
static void fill_rows(int y0,int y1,int x0,int x1,u32 col){
 for(int y=y0;y<=y1;y++)for(int x=x0;x<=x1;x++)lcd[y][x]=col;
}
int main(){
 const unsigned keys[3]={GX9_K_DISP,GX9_K_FN1,GX9_K_AF_AE_LOCK};
 for(int k=0;k<3;k++)for(int j=0;j<4;j++){
  unsigned key=keys[k];
  g_ui.bind_map=(u8)(j<<(2*k));ev=0;replay_bits=0;replay_scans=0;
  feed(key);
  if(j==0){
   assert(last_v==key && !ev && !disp_hold_scans);
   for(int t=0;t<9;t++){feed(key);assert(last_v==key && !ev && !disp_hold_scans);}
   feed(0);assert(!replay_bits && !replay_scans);
  }else{
   assert(last_v==0);feed(0);assert(!ev && replay_bits==key);
   replay_bits=0;replay_scans=0;
   for(int t=0;t<9;t++)feed(key);assert(ev==j);feed(0);
  }
 }
 /* Disabled DISP + enabled AF/AE LOCK -> AF/AE LOCK shortcut still works cleanly */
 g_ui.bind_map=(u8)(2u<<4);ev=0;replay_bits=0;replay_scans=0;
 feed(GX9_K_DISP|GX9_K_AF_AE_LOCK);
 assert((last_v & GX9_K_DISP)==GX9_K_DISP && (last_v & GX9_K_AF_AE_LOCK)==0u);
 for(int t=0;t<6;t++)feed(GX9_K_DISP|GX9_K_AF_AE_LOCK);
 assert(ev==EV_OPEN_PEEK);feed(0);

 /* Q.MENU open grace (<400ms), 8s sustained 3-zone Custom Q-Menu (top y=50..78 + lower y=344..418),
  * shortcut yield while modal, graceful half-shutter dismiss, non-Q exit recovery, PLAY clear,
  * and Live View top-icon + dial-only rejection. */
 memset(lcd,0,sizeof lcd);clk=100;
 feed(GX9_K_Q_MENU);feed(0);
 clk=350;assert(gx9_detect_qmenu_uc(GX9_OSD0)==1u);
 fill_rows(50,78,120,740,0x404040d0u);
 fill_rows(350,418,160,700,0x404040d0u);
 clk=8000;assert(gx9_detect_qmenu_uc(GX9_OSD0)==1u);
 g_ui.bind_map=1u;ev=0;disp_hold_scans=0;
 feed(GX9_K_DISP);assert(!ev && !disp_hold_scans);feed(0);

 /* Half-shutter enters graceful closing (req=2): yields while Q pixels remain, clears cleanly once gone */
 feed(GX9_K_SHUTTER_HALF);feed(0);
 assert(g_hud_qmenu_req==2u && gx9_detect_qmenu_uc(GX9_OSD0)==1u);
 memset(lcd,0,sizeof lcd);
 g_hud_native_modal=gx9_detect_qmenu_uc(GX9_OSD0);
 assert(!g_hud_native_modal && !g_hud_qmenu_req);

 /* Non-Q-key exit (MENU/Touch Return) past 400ms open grace recovers cleanly */
 clk=9000;feed(GX9_K_Q_MENU);feed(0);
 clk=9500;g_hud_native_modal=gx9_detect_qmenu_uc(GX9_OSD0);
 assert(!g_hud_native_modal && !g_hud_qmenu_req);

 /* PLAY key immediately clears modal + req */
 clk=10000;feed(GX9_K_Q_MENU);feed(0);
 feed(GX9_K_PLAY);feed(0);
 assert(!g_hud_native_modal && !g_hud_qmenu_req);

 /* 3-zone classifier: Live View top icons (y=4..44) + dial overlay (y=345..405) must NOT trigger Q-Menu;
  * touch-opened Custom Q-Menu (top y=50..78 + lower) and Preset Q-Menu (upper y=120..210 + lower) MUST trigger! */
 fill_rows(4,44,100,760,0xffffffd0u);
 fill_rows(345,405,160,700,0x808080d0u);
 assert(gx9_detect_qmenu_uc(GX9_OSD0)==0u);
 fill_rows(50,78,120,740,0x404040d0u);
 assert(gx9_detect_qmenu_uc(GX9_OSD0)==1u);
 memset(lcd,0,sizeof lcd);
 fill_rows(120,210,140,700,0x505050d0u);
 fill_rows(345,405,160,700,0x505050d0u);
 assert(gx9_detect_qmenu_uc(GX9_OSD0)==1u);

 /* Dark backdrop (0x080808ff) + inter-column sparse white lower tiles across 0..12000ms (>8s) */
 memset(lcd,0,sizeof lcd);
 clk=20000;feed(GX9_K_Q_MENU);feed(0);
 for(int y=86;y<299;y+=26)for(int j=0;j<12;j++)for(int x=140;x<701;x++)lcd[y+j][x]=0x080808ffu;
 for(int x=181;x<700;x+=40)for(int y=344;y<420;y++)for(int i=0;i<18;i++)lcd[y][x+i]=0xffffffffu;
 for(u32 dt=0;dt<=12000;dt+=200){clk=20000+dt;assert(gx9_detect_qmenu_uc(GX9_OSD0)==1u);}
 feed(GX9_K_Q_MENU);feed(0);assert(g_hud_qmenu_req==2u && gx9_detect_qmenu_uc(GX9_OSD0)==1u);
 memset(lcd,0,sizeof lcd);g_hud_native_modal=gx9_detect_qmenu_uc(GX9_OSD0);
 assert(!g_hud_native_modal && !g_hud_qmenu_req);

 puts("PASS DISP/Fn1/AF_AE_LOCK shortcuts + 3-zone Q-Menu 8s + dark/sparse 12s + graceful shutter/PLAY/non-Q release");
}
''')
