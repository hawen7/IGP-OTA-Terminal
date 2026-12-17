/**
  * @file    app_gui.c 模板 v4.0 —— 仪表盘风格（LVGL 8, 320x240 横屏）
  *
  *  v4.0 变更：
  *   - 修复底部导航跳转崩溃：旧版 build_main 时 scr_net/scr_ota 尚未创建，
  *     pages[] 里是 NULL，点"网络/升级"按钮 lv_scr_load_anim(NULL) 直接 HardFault
  *   - 修复无人值守长时间运行崩溃：网络页日志框只增不减，LVGL 32K 内存池被
  *     逐渐耗尽；改为环形截断日志（保留最近若干行），并把内存池 32K->44K
  *   - 监控页重做（参考主流 320x240 仪表盘设计）：
  *     顶部云端状态胶囊 + 大号 48px 温度主卡（数值变色）+ 湿度卡 + 灯光卡
  *     + 温度历史滚动曲线（lv_chart）+ 底部高亮导航
  *   - 支持免登录：GUI_LOGIN_ENABLE=0 时开机直接进监控页
  *   - 网络页增加"上报次数"实时显示
  */
#include "app_gui.h"
#include "lvgl.h"
#include "lv_port_disp.h"
#include "lv_port_indev.h"
#include "cmsis_os.h"
#include "app_sensor.h"
#include "app_mqtt.h"
#include "app_ota.h"
#include "app_config.h"
#include "bsp_uart_debug.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define printf app_printf
LV_FONT_DECLARE(lv_font_cn_20);

/* ---------------- 调色板 ---------------- */
#define COL_BG     lv_color_hex(0x0E1216)   /* 页面背景 */
#define COL_CARD   lv_color_hex(0x1B2129)   /* 卡片背景 */
#define COL_CARD2  lv_color_hex(0x141A21)   /* 卡片渐变底 */
#define COL_TEXT   lv_color_hex(0xE8EAED)   /* 主文字 */
#define COL_MUTED  lv_color_hex(0x9AA0A6)   /* 次要文字 */
#define COL_ACC    lv_palette_main(LV_PALETTE_CYAN)
#define COL_GOOD   lv_palette_main(LV_PALETTE_GREEN)
#define COL_BAD    lv_palette_main(LV_PALETTE_RED)
#define COL_WARM   lv_palette_main(LV_PALETTE_AMBER)

/* ---------------- guiTask ---------------- */
static osThreadId_t gui_task_handle;
static const osThreadAttr_t gui_attr = {
    .name = "guiTask", .stack_size = 4096,
    .priority = (osPriority_t) osPriorityNormal,
};

/* ---------------- 屏幕与控件 ---------------- */
static lv_obj_t *scr_main, *scr_net, *scr_ota;
#if GUI_LOGIN_ENABLE
static lv_obj_t *scr_login;
#endif
static lv_obj_t *pages[3];      /* 导航目标，gui_task 里统一填好 */

/* login（仅 GUI_LOGIN_ENABLE=1 时编译） */
#if GUI_LOGIN_ENABLE
static lv_obj_t *ta_pwd;
static lv_obj_t *toast;
static lv_timer_t *toast_timer;
#endif

/* monitor */
static lv_obj_t *pill_cloud;    /* 顶部云端状态胶囊 */
static lv_obj_t *lb_cloud;      /* 胶囊里的文字 */
static lv_obj_t *lb_temp;       /* 32px 温度数字 */
static lv_obj_t *lb_hum;        /* 32px 湿度数字 */
static lv_obj_t *chart_t;       /* 温度曲线 */
static lv_obj_t *chart_h;       /* 湿度曲线 */
static lv_chart_series_t *ser_temp, *ser_hum;

/* net */
static lv_obj_t *lb_cloud_state;
static lv_obj_t *lb_pub;        /* 上报次数 */
static lv_obj_t *ta_log;

/* ota */
static lv_obj_t *bar_ota, *lb_pct, *lb_ota_status;

/* ---------------- 通用小部件 ---------------- */


/* 深色圆角卡片（带上下渐变，更有质感） */
static lv_obj_t *card_create(lv_obj_t *parent, lv_coord_t w, lv_coord_t h)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, COL_CARD, 0);
    lv_obj_set_style_bg_grad_color(c, COL_CARD2, 0);
    lv_obj_set_style_bg_grad_dir(c, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_radius(c, 10, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    return c;
}

/* 小标签（中文 20px，可配色） */
static lv_obj_t *label_cn(lv_obj_t *parent, const char *txt, lv_color_t color)
{
    lv_obj_t *lb = lv_label_create(parent);
    lv_label_set_text(lb, txt);
    lv_obj_set_style_text_font(lb, &lv_font_cn_20, 0);
    lv_obj_set_style_text_color(lb, color, 0);
    return lb;
}

/* 页头标题 */
static void page_header(lv_obj_t *scr, const char *title)
{
    lv_obj_t *lb = label_cn(scr, title, COL_TEXT);
    lv_obj_align(lb, LV_ALIGN_TOP_LEFT, 12, 5);
}

/* ---------------- 底部导航（v4 修复 NULL 崩溃） ---------------- */
static void nav_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (pages[idx] == NULL || pages[idx] == lv_scr_act()) return;
    /* 瞬时切换：软渲染下全屏滑动动画帧率不够，反而显得卡；直接切最流畅 */
    lv_scr_load_anim(pages[idx], LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

static void tabbar_create(lv_obj_t *scr, int active)
{
    static const char *txt[3] = { "\347\233\221\346\216\247", "\347\275\221\347\273\234", "\345\215\207\347\272\247" };
    static const char *sym[3] =
        { LV_SYMBOL_HOME, LV_SYMBOL_WIFI, LV_SYMBOL_DOWNLOAD };
    int i;

    for (i = 0; i < 3; i++) {
        lv_obj_t *btn = lv_btn_create(scr);
        lv_obj_set_size(btn, 100, 28);
        lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, -105 + i * 105, -2);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_bg_color(btn, COL_CARD, 0);
        lv_obj_add_event_cb(btn, nav_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *ic = lv_label_create(btn);
        lv_label_set_text(ic, sym[i]);
        lv_obj_set_style_text_font(ic, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(ic, COL_MUTED, 0);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 16, 0);

        lv_obj_t *lb = lv_label_create(btn);
        lv_label_set_text(lb, txt[i]);
        lv_obj_set_style_text_font(lb, &lv_font_cn_20, 0);
        lv_obj_set_style_text_color(lb, COL_MUTED, 0);
        lv_obj_align_to(lb, ic, LV_ALIGN_OUT_RIGHT_MID, 5, 0);

        if (i == active) {      /* 当前页高亮 */
            lv_obj_set_style_bg_color(btn, COL_ACC, 0);
            lv_obj_set_style_text_color(ic, lv_color_hex(0x06282E), 0);
            lv_obj_set_style_text_color(lb, lv_color_hex(0x06282E), 0);
        }
    }
}

#if GUI_LOGIN_ENABLE
/* ================= 登录页（GUI_LOGIN_ENABLE=1 时才编译） ================= */
static void login_try(void)
{
    const char *pwd = lv_textarea_get_text(ta_pwd);
    if (pwd != NULL && strcmp(pwd, "123456") == 0) {
        lv_textarea_set_text(ta_pwd, "");
        lv_scr_load_anim(scr_main, LV_SCR_LOAD_ANIM_MOVE_LEFT, 150, 0, false);
    }
    else {
        lv_obj_clear_flag(toast, LV_OBJ_FLAG_HIDDEN);
        if (toast_timer) { lv_timer_reset(toast_timer); lv_timer_resume(toast_timer); }
    }
}

static void login_btn_cb(lv_event_t *e) { (void)e; login_try(); }

static void keypad_cb(lv_event_t *e)
{
    lv_obj_t *km = lv_event_get_target(e);
    const char *txt = lv_btnmatrix_get_btn_text(km, lv_btnmatrix_get_selected_btn(km));
    if (txt == NULL) return;
    if (strcmp(txt, "\345\210\240\351\231\244") == 0)      lv_textarea_del_char(ta_pwd);
    else if (strcmp(txt, "\346\270\205\347\251\272") == 0) lv_textarea_set_text(ta_pwd, "");
    else if (strlen(txt) == 1)         lv_textarea_add_char(ta_pwd, txt[0]);
}

static void toast_timer_cb(lv_timer_t *t)
{
    lv_obj_add_flag(toast, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(t);
}

static const char *keypad_map[] = { "1", "2", "3", "\n",
                                    "4", "5", "6", "\n",
                                    "7", "8", "9", "\n",
                                    "\345\210\240\351\231\244", "0", "\346\270\205\347\251\272", "" };

static void build_login(void)
{
    scr_login = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr_login, COL_BG, 0);

    lv_obj_t *lb = label_cn(scr_login, "\350\256\276\345\244\207\346\216\247\345\210\266\345\217\260", COL_TEXT);
    lv_obj_align(lb, LV_ALIGN_TOP_MID, 0, 6);

    ta_pwd = lv_textarea_create(scr_login);
    lv_textarea_set_one_line(ta_pwd, true);
    lv_textarea_set_password_mode(ta_pwd, true);
    lv_textarea_set_accepted_chars(ta_pwd, "0123456789");
    lv_textarea_set_max_length(ta_pwd, 8);
    lv_textarea_set_placeholder_text(ta_pwd, "PIN");
    lv_obj_set_size(ta_pwd, 220, 34);
    lv_obj_align(ta_pwd, LV_ALIGN_TOP_MID, 0, 32);
    lv_obj_set_style_text_font(ta_pwd, &lv_font_montserrat_16, 0);
    lv_obj_set_style_bg_color(ta_pwd, COL_CARD, 0);
    lv_obj_set_style_border_color(ta_pwd, lv_color_hex(0x3A4048), 0);

    lv_obj_t *btn_go = lv_btn_create(scr_login);
    lv_obj_set_size(btn_go, 220, 36);
    lv_obj_align(btn_go, LV_ALIGN_TOP_MID, 0, 70);
    lv_obj_set_style_radius(btn_go, 8, 0);
    lv_obj_set_style_bg_color(btn_go, COL_ACC, 0);
    lv_obj_add_event_cb(btn_go, login_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lb_go = lv_label_create(btn_go);
    lv_label_set_text(lb_go, "\347\231\273\345\275\225");
    lv_obj_set_style_text_font(lb_go, &lv_font_cn_20, 0);
    lv_obj_set_style_text_color(lb_go, lv_color_hex(0x06282E), 0);
    lv_obj_center(lb_go);

    lv_obj_t *km = lv_btnmatrix_create(scr_login);
    lv_btnmatrix_set_map(km, keypad_map);
    lv_obj_set_size(km, 220, 128);
    lv_obj_align(km, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_obj_set_style_bg_color(km, COL_CARD, 0);
    lv_obj_set_style_border_width(km, 0, 0);
    lv_obj_set_style_pad_all(km, 3, 0);
    lv_obj_set_style_pad_row(km, 2, 0);
    lv_obj_set_style_pad_column(km, 2, 0);
    lv_obj_set_style_bg_color(km, lv_color_hex(0x2A323C), LV_PART_ITEMS);
    lv_obj_set_style_radius(km, 6, LV_PART_ITEMS);
    lv_obj_set_style_text_font(km, &lv_font_cn_20, LV_PART_ITEMS);
    lv_obj_set_style_text_color(km, COL_TEXT, LV_PART_ITEMS);
    lv_obj_add_event_cb(km, keypad_cb, LV_EVENT_VALUE_CHANGED, NULL);

    toast = lv_obj_create(scr_login);
    lv_obj_remove_style_all(toast);
    lv_obj_set_size(toast, 220, 34);
    lv_obj_align(toast, LV_ALIGN_TOP_MID, 0, 32);
    lv_obj_set_style_bg_color(toast, COL_BAD, 0);
    lv_obj_set_style_bg_opa(toast, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(toast, 6, 0);
    lv_obj_add_flag(toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *lb_err = label_cn(toast, "\345\257\206\347\240\201\351\224\231\350\257\257\357\274\214\350\257\267\351\207\215\350\257\225", lv_color_white());
    lv_obj_center(lb_err);

    toast_timer = lv_timer_create(toast_timer_cb, 1500, NULL);
    lv_timer_pause(toast_timer);
}
#endif /* GUI_LOGIN_ENABLE */

/* ================= 监控页（v4.1 仪表盘：大曲线双线版） ================= */

/* 温度按数值变色：凉=青，舒适=绿，热=橙 */
static lv_color_t temp_color(int32_t t)
{
    if (t < 18) return COL_ACC;
    if (t <= 28) return COL_GOOD;
    return COL_WARM;
}

/* 迷你曲线：统一风格（无点 2px 实线、滚动 SHIFT、无滚动） */
static lv_obj_t *mini_chart(lv_obj_t *parent, int32_t lo, int32_t hi)
{
    lv_obj_t *c = lv_chart_create(parent);
    lv_obj_set_size(c, 296, 54);
    lv_obj_align(c, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_chart_set_type(c, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(c, 48);
    lv_chart_set_range(c, LV_CHART_AXIS_PRIMARY_Y, lo, hi);
    lv_chart_set_update_mode(c, LV_CHART_UPDATE_MODE_SHIFT);
    lv_chart_set_div_line_count(c, 3, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_top(c, 1, 0);
    lv_obj_set_style_pad_bottom(c, 1, 0);
    lv_obj_set_style_pad_left(c, 2, 0);
    lv_obj_set_style_pad_right(c, 2, 0);
    lv_obj_set_style_line_color(c, lv_color_hex(0x252D37), LV_PART_MAIN);
    lv_obj_set_style_line_color(c, lv_color_hex(0x252D37), LV_PART_ITEMS);
    lv_obj_set_style_line_width(c, 2, LV_PART_ITEMS);       /* 2px 实线 */
    lv_obj_set_style_width(c, 0, LV_PART_INDICATOR);        /* 圆点尺寸设 0 = 不画点 */
    lv_obj_set_style_height(c, 0, LV_PART_INDICATOR);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

static void build_main(void)
{
    scr_main = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr_main, COL_BG, 0);

    /* --- 顶部：标题 + 云端状态胶囊 --- */
    page_header(scr_main, "\347\216\257\345\242\203\347\233\221\346\265\213\347\253\231");

    pill_cloud = lv_obj_create(scr_main);
    lv_obj_remove_style_all(pill_cloud);
    lv_obj_set_size(pill_cloud, 104, 24);
    lv_obj_align(pill_cloud, LV_ALIGN_TOP_RIGHT, -8, 4);
    lv_obj_set_style_bg_color(pill_cloud, COL_BAD, 0);
    lv_obj_set_style_bg_opa(pill_cloud, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pill_cloud, 12, 0);
    lv_obj_clear_flag(pill_cloud, LV_OBJ_FLAG_SCROLLABLE);
    lb_cloud = lv_label_create(pill_cloud);
    lv_label_set_text(lb_cloud, "\346\234\252\350\277\236\346\216\245");
    lv_obj_set_style_text_font(lb_cloud, &lv_font_cn_20, 0);
    lv_obj_set_style_text_color(lb_cloud, lv_color_white(), 0);
    lv_obj_center(lb_cloud);

    /* --- 温度区块：数值在上，曲线在下 --- */
    lv_obj_t *c_temp = card_create(scr_main, 308, 84);
    lv_obj_align(c_temp, LV_ALIGN_TOP_LEFT, 6, 30);
    lv_obj_t *t1 = label_cn(c_temp, "\346\270\251\345\272\246", COL_ACC);
    lv_obj_align(t1, LV_ALIGN_TOP_LEFT, 12, 2);
    lb_temp = lv_label_create(c_temp);
    lv_label_set_text(lb_temp, "--\302\260C");
    lv_obj_set_style_text_font(lb_temp, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lb_temp, COL_ACC, 0);
    lv_obj_align(lb_temp, LV_ALIGN_TOP_RIGHT, -12, -2);
    chart_t = mini_chart(c_temp, 0, 50);
    ser_temp = lv_chart_add_series(chart_t, COL_ACC, LV_CHART_AXIS_PRIMARY_Y);

    /* --- 湿度区块：数值在上，曲线在下 --- */
    lv_obj_t *c_hum = card_create(scr_main, 308, 84);
    lv_obj_align(c_hum, LV_ALIGN_TOP_LEFT, 6, 118);
    lv_obj_t *t2 = label_cn(c_hum, "\346\271\277\345\272\246", COL_WARM);
    lv_obj_align(t2, LV_ALIGN_TOP_LEFT, 12, 2);
    lb_hum = lv_label_create(c_hum);
    lv_label_set_text(lb_hum, "--%");
    lv_obj_set_style_text_font(lb_hum, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lb_hum, COL_WARM, 0);
    lv_obj_align(lb_hum, LV_ALIGN_TOP_RIGHT, -12, -2);
    chart_h = mini_chart(c_hum, 0, 100);
    ser_hum  = lv_chart_add_series(chart_h, COL_WARM, LV_CHART_AXIS_PRIMARY_Y);

    tabbar_create(scr_main, 0);
}

/* ================= 网络页 ================= */
static void pub_btn_cb(lv_event_t *e) { (void)e; app_mqtt_pub_now(); }

/* 环形截断日志：固定缓冲，防止 LVGL 内存池被无限增长的日志耗尽（v4 崩溃修复） */
#define LOG_CAP 384
static char logbuf[LOG_CAP];

static void log_append(const char *line)
{
    if (ta_log == NULL) return;
    size_t used = strlen(logbuf);
    size_t need = strlen(line) + 1;              /* + 换行符 */
    while (used + need + 1 > sizeof(logbuf)) {   /* 装不下就丢最老的行 */
        char *nl = strchr(logbuf, '\n');
        if (nl == NULL) { logbuf[0] = '\0'; used = 0; break; }
        memmove(logbuf, nl + 1, strlen(nl + 1) + 1);
        used = strlen(logbuf);
    }
    used = strlen(logbuf);
    if (used) logbuf[used++] = '\n';
    strcpy(logbuf + used, line);
    lv_textarea_set_text(ta_log, logbuf);
}

static void build_net(void)
{
    scr_net = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr_net, COL_BG, 0);

    lv_obj_t *rt = NULL;
    page_header(scr_net, "\347\275\221\347\273\234\347\212\266\346\200\201");
    rt = lv_label_create(scr_net);
    lv_obj_set_style_text_font(rt, &lv_font_cn_20, 0);
    lv_obj_set_style_text_color(rt, COL_MUTED, 0);
    lv_obj_align(rt, LV_ALIGN_TOP_RIGHT, -12, 9);
    lv_label_set_text(rt, "\346\234\252\350\277\236\346\216\245");
    lb_cloud_state = rt;

    lv_obj_t *lb1 = label_cn(scr_net, "\347\203\255\347\202\271\357\274\232" ESP_WIFI_SSID, COL_TEXT);
    lv_obj_align(lb1, LV_ALIGN_TOP_LEFT, 14, 38);

    lv_obj_t *lb2 = label_cn(scr_net, "\350\256\276\345\244\207\357\274\232" ONENET_PID " / " ONENET_DEV, COL_TEXT);
    lv_obj_align(lb2, LV_ALIGN_TOP_LEFT, 14, 64);

    /* 上报次数（实时） */
    lb_pub = lv_label_create(scr_net);
    lv_label_set_text(lb_pub, "\344\270\212\346\212\245\357\274\2320 \346\254\241");
    lv_obj_set_style_text_font(lb_pub, &lv_font_cn_20, 0);
    lv_obj_set_style_text_color(lb_pub, COL_MUTED, 0);
    lv_obj_align(lb_pub, LV_ALIGN_TOP_LEFT, 14, 90);

    lv_obj_t *btn = lv_btn_create(scr_net);
    lv_obj_set_size(btn, 120, 38);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -12, 64);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, pub_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbp = label_cn(btn, "\347\253\213\345\215\263\344\270\212\346\212\245", COL_TEXT);
    lv_obj_center(lbp);

    lv_obj_t *lb4 = label_cn(scr_net, "\344\272\213\344\273\266\346\227\245\345\277\227", COL_MUTED);
    lv_obj_align(lb4, LV_ALIGN_TOP_LEFT, 14, 116);

    ta_log = lv_textarea_create(scr_net);
    lv_obj_set_size(ta_log, 292, 54);
    lv_obj_align(ta_log, LV_ALIGN_BOTTOM_MID, 0, -34);
    lv_obj_set_style_text_font(ta_log, &lv_font_montserrat_14, 0);
    lv_obj_set_style_bg_color(ta_log, COL_CARD, 0);
    lv_obj_set_style_border_width(ta_log, 0, 0);
    lv_textarea_set_text(ta_log, "[sys] gui ready");

    tabbar_create(scr_net, 1);
}

/* ================= 升级页 ================= */
static void ota_btn_cb(lv_event_t *e) { (void)e; app_ota_manual_check(); }

static void build_ota(void)
{
    scr_ota = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr_ota, COL_BG, 0);

    lv_obj_t *rt = NULL;
    page_header(scr_ota, "\345\233\272\344\273\266\345\215\207\347\272\247");
    rt = lv_label_create(scr_ota);
    lv_obj_set_style_text_font(rt, &lv_font_cn_20, 0);
    lv_obj_set_style_text_color(rt, COL_MUTED, 0);
    lv_obj_align(rt, LV_ALIGN_TOP_RIGHT, -12, 9);
    lv_label_set_text_fmt(rt, "\345\275\223\345\211\215\347\211\210\346\234\254\357\274\232%s", OTA_DEV_VERSION);

    lb_ota_status = label_cn(scr_ota, "\345\276\205\346\234\272\344\270\255\357\274\214\346\257\2171\345\210\206\351\222\237\350\207\252\345\212\250\346\243\200\346\237\245", COL_MUTED);
    lv_obj_align(lb_ota_status, LV_ALIGN_TOP_MID, 0, 46);

    bar_ota = lv_bar_create(scr_ota);
    lv_obj_set_size(bar_ota, 280, 16);
    lv_obj_align(bar_ota, LV_ALIGN_TOP_MID, 0, 88);
    lv_bar_set_range(bar_ota, 0, 100);
    lv_bar_set_value(bar_ota, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar_ota, lv_color_hex(0x2A323C), LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar_ota, COL_ACC, LV_PART_INDICATOR);

    lb_pct = lv_label_create(scr_ota);
    lv_label_set_text(lb_pct, "0%");
    lv_obj_set_style_text_font(lb_pct, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lb_pct, COL_TEXT, 0);
    lv_obj_align(lb_pct, LV_ALIGN_TOP_MID, 0, 110);

    lv_obj_t *btn = lv_btn_create(scr_ota);
    lv_obj_set_size(btn, 200, 42);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -40);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, ota_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbb = label_cn(btn, "\346\243\200\346\237\245\346\233\264\346\226\260", COL_TEXT);
    lv_obj_center(lbb);

    tabbar_create(scr_ota, 2);
}

/* ================= 数据刷新（1s，只在变化时动 UI） ================= */

/* 温度纵轴自动缩放：跟随最近数据 min/max（3 度边距，最小跨 6 度），
 * 变化再小也能放大占满图高；全屏无数据时不动 */
static void chart_autorange(void)
{
    static int32_t s_lo = -32768, s_hi = -32768;
    const lv_coord_t *a = lv_chart_get_y_array(chart_t, ser_temp);
    uint16_t n = lv_chart_get_point_count(chart_t), i;
    int32_t mn = INT32_MAX, mx = INT32_MIN;
    for (i = 0; i < n; i++) {
        if (a[i] == LV_CHART_POINT_NONE) continue;
        if (a[i] < mn) mn = a[i];
        if (a[i] > mx) mx = a[i];
    }
    if (mn == INT32_MAX) return;
    int32_t lo = mn - 3, hi = mx + 3;
    if (hi - lo < 6) { int32_t c = (mn + mx) / 2; lo = c - 3; hi = c + 3; }
    if (lo < -10) lo = -10;
    if (hi > 60)  hi = 60;
    if (lo != s_lo || hi != s_hi) {
        lv_chart_set_range(chart_t, LV_CHART_AXIS_PRIMARY_Y, lo, hi);
        s_lo = lo; s_hi = hi;
    }
}

static int32_t  last_t10 = -32768, last_h10 = -32768;
static uint8_t  last_online = 0xFF, last_stage = 0xFF, last_pct = 0xFF;
static uint32_t last_cnt = 0xFFFFFFFF;
static uint16_t chart_tick = 99;    /* 上电先推一个点 */
static uint16_t diag_tick = 0;

static void refresh_cb(lv_timer_t *t)
{
    (void)t;
    int32_t cur_t10 = -32768, cur_h10 = -32768;

    /* 传感器 -> 仪表 */
    sensor_msg_t env;
    if (app_sensor_get_latest(&env)) {
        int32_t t10 = env.temp_x10, h10 = env.hum_x10;
        cur_t10 = t10;
        cur_h10 = h10;
        if (t10 != last_t10) {
            int32_t tv = t10 / 10; if (tv < 0) tv = 0;
            lv_color_t tc = temp_color(tv);
            lv_label_set_text_fmt(lb_temp, "%d.%d\302\260C",
                                  (int)(t10 / 10),
                                  (int)(t10 % 10 < 0 ? -t10 % 10 : t10 % 10));
            lv_obj_set_style_text_color(lb_temp, tc, 0);
            last_t10 = t10;
        }
        if (h10 != last_h10) {
            lv_label_set_text_fmt(lb_hum, "%d.%d%%",
                                  (int)(h10 / 10), (int)(h10 % 10));
            last_h10 = h10;
        }
    }

    /* 双曲线：每 2s 推一个点（与 DHT11 读取周期对齐，数据一变就上图） */
    if (++chart_tick >= 8) {
        chart_tick = 0;
        lv_chart_set_next_value(chart_t, ser_temp,
                                cur_t10 > -32768 ? cur_t10 / 10 : LV_CHART_POINT_NONE);
        lv_chart_set_next_value(chart_h, ser_hum,
                                cur_h10 > -32768 ? cur_h10 / 10 : LV_CHART_POINT_NONE);
        chart_autorange();
    }

    /* 上报次数（网络页） */
    uint32_t cnt = app_mqtt_pub_count();
    if (cnt != last_cnt) {
        lv_label_set_text_fmt(lb_pub, "\344\270\212\346\212\245\357\274\232%lu \346\254\241", (unsigned long)cnt);
        last_cnt = cnt;
    }

    /* 云端状态（监控页胶囊 + 网络页文字） */
    uint8_t online = app_mqtt_online();
    if (online != last_online) {
        lv_obj_set_style_bg_color(pill_cloud, online ? COL_GOOD : COL_BAD, 0);
        lv_label_set_text(lb_cloud, online ? "\345\267\262\350\277\236\346\216\245" : "\346\234\252\350\277\236\346\216\245");
        lv_label_set_text(lb_cloud_state, online ? "\345\267\262\350\277\236\346\216\245" : "\346\234\252\350\277\236\346\216\245");
        lv_obj_set_style_text_color(lb_cloud_state, online ? COL_GOOD : COL_BAD, 0);
        if (online != 0xFF)
            log_append(online ? "[net] OneNET online" : "[net] OneNET offline");
        last_online = online;
    }

    /* OTA 进度 */
    uint8_t stage, pct;
    app_ota_gui_status(&stage, &pct);
    if (stage != last_stage) {
        const char *st;
        if      (stage == 1) st = "\346\255\243\345\234\250\346\243\200\346\237\245\344\273\273\345\212\241...";
        else if (stage == 2) st = "\346\255\243\345\234\250\344\270\213\350\275\275\345\233\272\344\273\266...";
        else if (stage == 3) st = "\345\215\207\347\272\247\345\256\214\346\210\220\357\274\214\345\215\263\345\260\206\351\207\215\345\220\257...";
        else                 st = "\345\276\205\346\234\272\344\270\255\357\274\214\346\257\2171\345\210\206\351\222\237\350\207\252\345\212\250\346\243\200\346\237\245";
        lv_label_set_text(lb_ota_status, st);
        last_stage = stage;
    }
    if (pct != last_pct) {
        lv_bar_set_value(bar_ota, pct, LV_ANIM_OFF);
        lv_label_set_text_fmt(lb_pct, "%u%%", pct);
        last_pct = pct;
    }

    /* 内存诊断：每 30s 串口打一次 LVGL 内存占用，方便定位崩溃 */
    if (++diag_tick >= 120) {   /* 250ms tick * 120 = 30s */
        diag_tick = 0;
        lv_mem_monitor_t m;
        lv_mem_monitor(&m);
        printf("[gui] lv_mem %d%% used, frag %d%%, free %u\r\n",
               (int)m.used_pct, (int)m.frag_pct, (unsigned)m.free_size);
    }
}

/* ================= guiTask ================= */
static void gui_task(void *argument)
{
    (void)argument;

    lv_init();
    lv_port_disp_init();      /* LCD 硬件 + LVGL 显示注册 */

    /* 深色主题（主色青、副色蓝灰），全局默认字体为中文 20px */
    lv_theme_t *th = lv_theme_default_init(lv_disp_get_default(),
                                           COL_ACC,
                                           lv_palette_main(LV_PALETTE_BLUE_GREY),
                                           true, &lv_font_cn_20);
    lv_disp_set_theme(NULL, th);

    lv_port_indev_init();     /* XPT2046 触摸 */

    build_main();             /* v4：先建好全部屏幕，再统一填导航表，杜绝 NULL 崩溃 */
    build_net();
    build_ota();
    pages[0] = scr_main;
    pages[1] = scr_net;
    pages[2] = scr_ota;

#if GUI_LOGIN_ENABLE
    build_login();
    lv_scr_load(scr_login);
#else
    lv_scr_load(scr_main);    /* 免登录：测试期直接进监控页 */
#endif

    lv_timer_create(refresh_cb, 250, NULL);   /* 250ms 快刷：数字/状态/OTA 进度跟手 */

    printf("[gui] task ready (320x240, LVGL %d.%d, dashboard v4)\r\n",
           (int)LVGL_VERSION_MAJOR, (int)LVGL_VERSION_MINOR);

    for (;;)
    {
        lv_tick_inc(5);
        lv_timer_handler();
        osDelay(5);
    }
}

void app_gui_init(void)
{
    gui_task_handle = osThreadNew(gui_task, NULL, &gui_attr);
    printf("[gui] task %s\r\n", (gui_task_handle != NULL) ? "created" : "create FAILED");
    (void)gui_task_handle;
}
