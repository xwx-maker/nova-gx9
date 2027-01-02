/* Host only. Build like sim_ui.c and run from gx9-studio. */
#define main simulator_main
#include "sim_ui.c"
#undef main
#include "../src/gx9_live.h"

static u32 frame[480][864], expected[480][864];
static gx9_ui_state_t ui;

static void paint(int x, int y, int w, int h)
{
    u32 band[UI_BAND_H * UI_SCR_W];
    for (int j=0; j<h; j+=UI_BAND_H) {
        int n = h-j < UI_BAND_H ? h-j : UI_BAND_H;
        gx9_ui_render_rect(&ui, x, y+j, w, n, 0, band);
        for (int k=0; k<n; k++) memcpy(&frame[y+j+k][x], band+k*w, w*sizeof(u32));
    }
}

static gx9_ui_hit_t tap(int x, int y, u32 kind, u32 param)
{
    gx9_ui_hit_t hit;
    assert(gx9_ui_hit_test(&ui, x, y, &hit));
    assert(hit.kind == kind && hit.param == param);
    return hit;
}

static void test_rows(u32 page, u32 count)
{
    ui.page = page;
    int step = 78;
    for (u32 top=0; top<=count-5; top++) {
        int height = 380;
        gx9_ui_hit_t h = tap(854, 54+top*(height-1)/(count-5), UI_HIT_SCROLL, top);
        gx9_ui_sync_list(&ui, h.param);
        gx9_ui_sync_list(&ui, -1);
        for (u32 i=0; i<5; i++) {
            u32 row = top+i;
            int slider = page == UI_PAGE_CAL ||
                (page == UI_PAGE_FINETUNE && (row<4 || row==7)) ||
                (page == UI_PAGE_ADJUST && row && row<7);
            int y = 75+i*step;
            tap(600, y, slider ? UI_HIT_SLIDER : UI_HIT_ROW, row);
            if (slider) for (int j=0; j<3; j++) {
                int x = page == UI_PAGE_CAL ? 470+j*177 :
                        page == UI_PAGE_FINETUNE ? 366+j*233 : 452+j*187;
                assert(tap(x,y,UI_HIT_SLIDER,row).val_pct == j*50);
            }
        }
    }
}

static void test_pixels(void)
{
    ui.page = UI_PAGE_FINETUNE;
    ui.ft_row = 2;
    ui.ft_scroll = 0;
    ui.cfg_saved_flash = 1;
    gx9_ui_hit_t hit;
    assert(!gx9_ui_hit_test(&ui,100,120,&hit));
    tap(30,23,UI_HIT_BACK,0);
    tap(810,20,UI_HIT_TOGGLE_LUT,0);
    tap(521,400,UI_HIT_ROW,4);
    tap(732,400,UI_HIT_ROW,4);
    for (int v=-4; v<=4; v+=4) {
        gx9_fx.value[FX_DENSITY] = v;
        paint(0,0,864,480);
        assert(frame[120][100] != 0);
        assert(frame[112][500] == C_CARD && frame[190][500] == C_CARD);
        assert(frame[268][599] == C_TXT_SUB);
        assert((frame[268][550] == g_theme_colors[0]) == (v<0));
        assert((frame[268][650] == g_theme_colors[0]) == (v>0));
        assert(frame[23][746] == C_GREEN);
    }
    /* Same idle strength field: reset 100% is muted, 0% is a change. */
    for (int reset=0; reset<2; reset++) {
        ui.rec.strength = reset ? 100 : 0;
        paint(730,54,105,68);
        int white=0, grey=0;
        for (int y=61;y<103;y++) for (int x=730;x<833;x++) {
            white += frame[y][x]==C_TXT;
            grey += frame[y][x]==C_TXT_SUB;
        }
        assert(reset ? (grey && !white) : (white && !grey));
    }
    ui.ft_row = 0;
    ui.rec.strength = 65;
    ui.toast_ticks = 5;
    strcpy(ui.toast_msg,"Save failed");
    paint(0,0,864,480);
    assert(frame[112][460] == g_theme_colors[0] && frame[112][800] != g_theme_colors[0]);
    assert(frame[23][746] != C_GREEN);
    ui.toast_ticks = 0;
    ui.page = UI_PAGE_ADJUST;
    ui.adj_row = 1;
    ui.adj_scroll = 0;
    tap(100,120,UI_HIT_PEEK,0);
    assert(!gx9_ui_hit_test(&ui,100,315,&hit));
    ui.curve_valid = 1;
    paint(0,0,864,480);
    assert(frame[120][100] == 0 && frame[315][100] != 0);
    ui.rec.contrast = -4;
    ui.adj_row = 6;
    gx9_ui_sync_list(&ui,-1);
    assert(ui.adj_scroll==2);
    for (int i=0;i<GX9_CURVE_PTS;i++) ui.lut_curve_q14[i] = i*16384/(GX9_CURVE_PTS-1);
    paint(16,ADJ_PLOT_Y,410,ADJ_PLOT_H);
    paint(434,52,418,386);
    memcpy(expected,frame,sizeof frame);
    paint(0,0,864,480);
    assert(!memcmp(expected,frame,sizeof frame));
}

static void test_frame(void)
{
    gx9_hud_state_t hud = {0};
    for (int fn=0; fn<2; fn++) {
        hud.fn_drawer_open = fn;
        hud.wm_enabled = 0;
        gx9_hud_render_full(&hud,&expected[0][0]);
        hud.wm_enabled = 1;
        gx9_hud_render_full(&hud,&frame[0][0]);
        int changed = 0;
        for (int y=0;y<480;y++) for (int x=0;x<864;x++)
            if (frame[y][x] != expected[y][x]) {
                assert(x>=780 && x<810 && y>=17 && y<39);
                changed++;
            }
        assert(changed == (fn ? 0 : 30*22-26*15));
    }
}

int main(void)
{
    static u8 assets[NOVAUI_MAX_SZ];
    FILE *f=fopen("dist/NOVAUI.BIN","rb");
    assert(f);
    size_t n=fread(assets,1,sizeof assets,f);
    assert(feof(f) && gx9_ui_init_assets(assets,n));
    fclose(f);
    gx9_hud_set_fonts(gx9_ui_get_font_v2(0),gx9_ui_get_font_v2(1),gx9_ui_get_font_wm());
    gx9_recipe_reset(&ui.rec);
    ui.lmgr_count=24;
    test_rows(UI_PAGE_FINETUNE,9);
    test_rows(UI_PAGE_ADJUST,8);
    test_rows(UI_PAGE_CAL,15);
    test_rows(UI_PAGE_WATERMARK,8);
    ui.page=UI_PAGE_INTERFACE;
    ui.iface_row=5; ui.iface_scroll=1; ui.prefs.reserved_anim=1;
    gx9_ui_sync_list(&ui,1);
    assert(!ui.iface_row && !ui.iface_scroll);
    for (unsigned i=0;i<5;i++) tap(600,75+i*78,UI_HIT_ROW,i);
    gx9_ui_hit_t obsolete;
    assert(!gx9_ui_hit_test(&ui,854,400,&obsolete));
    test_rows(UI_PAGE_LUT_MGR,24);
    test_pixels();
    test_frame();
    for (int d=-1; d<=1; d+=2) {
        u8 packet[0x54]={0};
        int front,rear;
        packet[0x3d]=d; packet[0x3f]=-d;
        gx9_read_dials(packet,&front,&rear);
        assert(front==d && rear==-d);
        packet[0x40]=-d; packet[0x3d]=d;
        gx9_read_dials(packet,&front,&rear);
        assert(front==-d && !rear);
    }
    puts("PASS menu: 45 viewports, touch, sliders, save error, partial repaint, WM/Fn, dial packets");
}
