/**
 * @file    main.c
 * @brief   上下班考勤系统 - 主程序 (基于LVGL v9框架)
 *
 * @details 基于GEC6818嵌入式Linux开发板的智能考勤管理系统。
 *          整合V4L2摄像头采集、LVGL图形界面、高德天气API、考勤记录管理。
 *
 * 启动流程:
 *   1. 信号注册 → 2. 同步原语初始化 → 3. 帧缓冲分配
 *   4. 高德API获取天气+地点+时间 → 5. 摄像头初始化
 *   6. 考勤模块加载 → 7. LVGL初始化 → 8. 创建GUI
 *   9. 创建摄像头线程 → 10. 进入LVGL主循环
 *
 * 多线程架构:
 * ┌─────────────────────────────────────────────┐
 * │              主线程 (GUI)                    │
 * │  LVGL事件循环 + 界面渲染 + 按钮事件          │
 * ├─────────────────────────────────────────────┤
 * │           摄像头采集线程                      │
 * │  V4L2帧采集 → YUYV→ARGB → 拍照响应          │
 * ├─────────────────────────────────────────────┤
 * │  同步原语 (5个):                             │
 * │  frame_mutex / record_mutex / display_mutex │
 * │  photo_sem / photo_done_sem                 │
 * └─────────────────────────────────────────────┘
 */

/*===========================================================================
 * 头文件包含
 *===========================================================================*/
#include "lvgl/lvgl.h"
#include "lvgl/demos/lv_demos.h"
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <errno.h>
#include <string.h>

#include "common.h"
#include "camera.h"
#include "attendance.h"
#include "weather.h"

/*===========================================================================
 * LVGL显示初始化
 *===========================================================================*/
static const char *getenv_default(const char *name, const char *dflt)
{
    return getenv(name) ?: dflt;
}

#if LV_USE_LINUX_FBDEV
static void lv_linux_disp_init(void)
{
    const char *device = getenv_default("LV_LINUX_FBDEV_DEVICE", "/dev/fb0");
    lv_display_t *disp = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(disp, device);
}
#elif LV_USE_LINUX_DRM
static void lv_linux_disp_init(void)
{
    const char *device = getenv_default("LV_LINUX_DRM_CARD", "/dev/dri/card0");
    lv_display_t *disp = lv_linux_drm_create();
    lv_linux_drm_set_file(disp, device, -1);
}
#elif LV_USE_SDL
static void lv_linux_disp_init(void)
{
    const int width  = atoi(getenv("LV_SDL_VIDEO_WIDTH") ?: "800");
    const int height = atoi(getenv("LV_SDL_VIDEO_HEIGHT") ?: "480");
    lv_sdl_window_create(width, height);
}
#else
#error "未配置LVGL显示后端"
#endif

/*===========================================================================
 * 外部资源声明
 *===========================================================================*/
LV_FONT_DECLARE(hwzs);    /* 中文字库 */

/*===========================================================================
 * 全局变量定义 (common.h中extern声明)
 *===========================================================================*/
pthread_mutex_t frame_mutex   = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t record_mutex  = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t display_mutex = PTHREAD_MUTEX_INITIALIZER;
sem_t           photo_sem;
sem_t           photo_done_sem;

volatile int g_running      = 1;
volatile int g_camera_ready = 0;

unsigned char *g_frame_buffer    = NULL;
unsigned int  *g_argb_frame      = NULL;
size_t         g_frame_size      = 0;
char           g_current_time_str[32] = {0};

attendance_record_t *g_record_head       = NULL;
int                  g_record_count      = 0;
volatile int         g_today_clocked_in  = 0;
volatile int         g_today_clocked_out = 0;

int g_year  = 2026;  int g_month = 6;  int g_day = 27;
int g_hour  = 9;     int g_minute = 0;  int g_second = 0;

/* 地点字符串 (启动时从天气API填充) */
static char g_location_str[64] = "地点: --";

/*===========================================================================
 * GUI组件全局引用
 *===========================================================================*/
static lv_obj_t *time_label        = NULL;
static lv_obj_t *date_label        = NULL;
static lv_obj_t *location_label    = NULL;
static lv_obj_t *clock_btn         = NULL;
static lv_obj_t *clock_btn_label   = NULL;
static lv_obj_t *record_list       = NULL;
static lv_obj_t *record_count_label= NULL;
static lv_obj_t *page1_calendar    = NULL;
static lv_obj_t *preview_image     = NULL;

static lv_image_dsc_t preview_img_dsc;
static unsigned char  preview_buf[CAM_PREVIEW_W * CAM_PREVIEW_H * 4];

/*===========================================================================
 * 函数前向声明
 *===========================================================================*/
static void refresh_records_cb(lv_event_t *e);
static void clock_btn_cb(lv_event_t *e);
static void create_page_attendance(lv_obj_t *tv);
static void create_page_records(lv_obj_t *tv);
static void create_page_stats(lv_obj_t *tv);

/*===========================================================================
 * 工具函数
 *===========================================================================*/
void get_current_time_str(char *buf, size_t size, const char *fmt)
{
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    if (tm_info && buf && size > 0) strftime(buf, size, fmt, tm_info);
}

void safe_strcpy(char *dst, const char *src, size_t max_len)
{
    if (!dst || !src || max_len == 0) return;
    strncpy(dst, src, max_len - 1);
    dst[max_len - 1] = '\0';
}

static void update_system_time(void)
{
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    if (tm_info) {
        g_year   = tm_info->tm_year + 1900;
        g_month  = tm_info->tm_mon + 1;
        g_day    = tm_info->tm_mday;
        g_hour   = tm_info->tm_hour;
        g_minute = tm_info->tm_min;
        g_second = tm_info->tm_sec;
    }
}

/*===========================================================================
 * LVGL定时器回调
 *===========================================================================*/

/** @brief 时钟+日期+日历 更新 (每秒) */
static void clock_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    update_system_time();

    /* 更新时钟 */
    if (time_label) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
                 g_hour, g_minute, g_second);
        lv_label_set_text(time_label, buf);
    }

    /* 更新日期 */
    if (date_label) {
        char buf[32];
        const char *wd[] = {"日","一","二","三","四","五","六"};
        time_t now = time(NULL);
        struct tm *t = localtime(&now);
        int w = t ? t->tm_wday : 0;
        snprintf(buf, sizeof(buf), "%d年%d月%d日  星期%s",
                 g_year, g_month, g_day, wd[w]);
        lv_label_set_text(date_label, buf);
    }

    /* 更新日历高亮 */
    if (page1_calendar) {
        lv_calendar_set_today_date(page1_calendar, g_year, g_month, g_day);
        lv_calendar_set_showed_date(page1_calendar, g_year, g_month);
        lv_calendar_date_t today = {g_year, g_month, g_day};
        lv_calendar_set_highlighted_dates(page1_calendar, &today, 1);
    }

    /* 更新打卡按钮状态 */
    if (clock_btn_label) {
        if (!g_today_clocked_in) {
            lv_label_set_text(clock_btn_label, "上班打卡");
            lv_obj_set_style_bg_color(clock_btn, lv_color_hex(0x2196F3), 0);
        } else if (!g_today_clocked_out) {
            lv_label_set_text(clock_btn_label, "下班打卡");
            lv_obj_set_style_bg_color(clock_btn, lv_color_hex(0xFF5722), 0);
        } else {
            lv_label_set_text(clock_btn_label, "今日已完成");
            lv_obj_set_style_bg_color(clock_btn, lv_color_hex(0x607D8B), 0);
        }
    }
}

/** @brief 摄像头预览更新 (每200ms) */
static void preview_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!g_camera_ready || !preview_image || !g_argb_frame) return;

    pthread_mutex_lock(&frame_mutex);
    unsigned int *scaled = malloc(CAM_PREVIEW_W * CAM_PREVIEW_H
                                  * sizeof(unsigned int));
    if (scaled) {
        scale_argb_image(g_argb_frame, scaled,
                         CAM_WIDTH, CAM_HEIGHT,
                         CAM_PREVIEW_W, CAM_PREVIEW_H);
        for (int y = 0; y < CAM_PREVIEW_H; y++) {
            for (int x = 0; x < CAM_PREVIEW_W; x++) {
                unsigned int px = scaled[y * CAM_PREVIEW_W + x];
                int idx = (y * CAM_PREVIEW_W + x) * 4;
                preview_buf[idx+0] = (px >> 0)  & 0xFF;
                preview_buf[idx+1] = (px >> 8)  & 0xFF;
                preview_buf[idx+2] = (px >> 16) & 0xFF;
                preview_buf[idx+3] = 0xFF;
            }
        }
        free(scaled);
    }
    pthread_mutex_unlock(&frame_mutex);
    lv_obj_invalidate(preview_image);
}

/*===========================================================================
 * 打卡按钮回调
 *===========================================================================*/
static void clock_btn_cb(lv_event_t *e)
{
    (void)e;

    if (!g_today_clocked_in) {
        /* ===== 上班打卡 ===== */
        printf("\n[GUI] >>> 上班打卡 <<<\n");
        char photo_path[256] = {0};
        int ret = attendance_clock_in(photo_path, sizeof(photo_path));

        if (ret == 0) {
            char buf[512];
            snprintf(buf, sizeof(buf),
                     "上班打卡成功!\n\n时间: %d-%02d-%02d %02d:%02d:%02d",
                     g_year, g_month, g_day, g_hour, g_minute, g_second);
            lv_obj_t *msg = lv_msgbox_create(NULL);
            lv_msgbox_add_title(msg, "打卡成功");
            lv_msgbox_add_text(msg, buf);
            lv_msgbox_add_close_button(msg);
            lv_obj_center(msg);
        } else if (ret != 1) {
            lv_obj_t *msg = lv_msgbox_create(NULL);
            lv_msgbox_add_title(msg, "错误");
            lv_msgbox_add_text(msg, "打卡失败! 请检查摄像头");
            lv_msgbox_add_close_button(msg);
            lv_obj_center(msg);
        }
    } else if (!g_today_clocked_out) {
        /* ===== 下班打卡 ===== */
        printf("\n[GUI] >>> 下班打卡 <<<\n");
        char photo_path[256] = {0};
        int ret = attendance_clock_out(photo_path, sizeof(photo_path));

        if (ret == 0) {
            char buf[512];
            snprintf(buf, sizeof(buf),
                     "下班打卡成功!\n\n时间: %d-%02d-%02d %02d:%02d:%02d\n"
                     "辛苦了，明天见!",
                     g_year, g_month, g_day, g_hour, g_minute, g_second);
            lv_obj_t *msg = lv_msgbox_create(NULL);
            lv_msgbox_add_title(msg, "打卡成功");
            lv_msgbox_add_text(msg, buf);
            lv_msgbox_add_close_button(msg);
            lv_obj_center(msg);
        } else if (ret != 1) {
            lv_obj_t *msg = lv_msgbox_create(NULL);
            lv_msgbox_add_title(msg, "错误");
            lv_msgbox_add_text(msg, "打卡失败! 请检查摄像头");
            lv_msgbox_add_close_button(msg);
            lv_obj_center(msg);
        }
    } else {
        lv_obj_t *msg = lv_msgbox_create(NULL);
        lv_msgbox_add_title(msg, "提示");
        lv_msgbox_add_text(msg, "今日打卡已完成!\n明天再来吧~");
        lv_msgbox_add_close_button(msg);
        lv_obj_center(msg);
    }
}

/*===========================================================================
 * 页面1: 考勤打卡主页
 *
 *  布局:
 *  ┌──────────────────────────────────────────┐
 *  │  考勤系统                                 │
 *  ├────────────────┬─────────────────────────┤
 *  │ [摄像头预览]   │  X年X月X日  星期X        │
 *  │   320x240      │  ┌───日历组件───┐        │
 *  │                │  │ 一二三...    │        │
 *  │                │  └────────────┘         │
 *  ├────────────────┴─────────────────────────┤
 *  │             HH:MM:SS                      │
 *  │  地点: 广东省-广州市    [上班/下班打卡]    │
 *  │              < 滑动换页 >                  │
 *  └──────────────────────────────────────────┘
 *===========================================================================*/
static void create_page_attendance(lv_obj_t *tv)
{
    lv_obj_t *page = lv_tileview_add_tile(tv, 0, 0,
                                          LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(page, lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);

    /* ---- 顶部标题栏 ---- */
    lv_obj_t *title_bar = lv_obj_create(page);
    lv_obj_set_size(title_bar, 800, 42);
    lv_obj_set_pos(title_bar, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);
    lv_obj_set_style_radius(title_bar, 0, 0);
    lv_obj_set_scrollbar_mode(title_bar, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *title_text = lv_label_create(title_bar);
    lv_label_set_text(title_text, "考勤系统");
    lv_obj_set_style_text_color(title_text, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title_text, &hwzs, 0);
    lv_obj_center(title_text);

    /* ---- 左侧: 摄像头预览 ---- */
    lv_obj_t *preview_cont = lv_obj_create(page);
    lv_obj_set_size(preview_cont, CAM_PREVIEW_W + 8, CAM_PREVIEW_H + 8);
    lv_obj_set_pos(preview_cont, 10, 50);
    lv_obj_set_style_bg_color(preview_cont, lv_color_hex(0x263238), 0);
    lv_obj_set_style_border_width(preview_cont, 3, 0);
    lv_obj_set_style_border_color(preview_cont, lv_color_hex(0x455A64), 0);
    lv_obj_set_style_radius(preview_cont, 8, 0);
    lv_obj_set_scrollbar_mode(preview_cont, LV_SCROLLBAR_MODE_OFF);

    preview_image = lv_image_create(preview_cont);
    preview_img_dsc.header.w      = CAM_PREVIEW_W;
    preview_img_dsc.header.h      = CAM_PREVIEW_H;
    preview_img_dsc.header.cf     = LV_COLOR_FORMAT_ARGB8888;
    preview_img_dsc.header.stride = CAM_PREVIEW_W * 4;
    preview_img_dsc.data          = preview_buf;
    preview_img_dsc.data_size     = sizeof(preview_buf);
    lv_image_set_src(preview_image, &preview_img_dsc);
    lv_obj_set_size(preview_image, CAM_PREVIEW_W, CAM_PREVIEW_H);
    lv_obj_center(preview_image);

    /* ---- 右上: 日期 ---- */
    date_label = lv_label_create(page);
    char date_buf[32];
    snprintf(date_buf, sizeof(date_buf), "%d年%d月%d日  星期一",
             g_year, g_month, g_day);
    lv_label_set_text(date_label, date_buf);
    lv_obj_set_style_text_color(date_label, lv_color_hex(0x37474F), 0);
    lv_obj_set_style_text_font(date_label, &hwzs, 0);
    lv_obj_set_pos(date_label, 355, 55);

    /* ---- 右上: 日历 ---- */
    page1_calendar = lv_calendar_create(page);
    lv_obj_set_size(page1_calendar, 240, 200);
    lv_obj_set_pos(page1_calendar, 355, 85);
    lv_obj_set_style_bg_color(page1_calendar, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(page1_calendar, 1, 0);
    lv_obj_set_style_border_color(page1_calendar, lv_color_hex(0xBDBDBD), 0);
    lv_obj_set_style_radius(page1_calendar, 6, 0);
    lv_obj_set_style_text_font(page1_calendar, &hwzs, 0);

    lv_calendar_set_today_date(page1_calendar, g_year, g_month, g_day);
    lv_calendar_set_showed_date(page1_calendar, g_year, g_month);
    lv_calendar_date_t today = {g_year, g_month, g_day};
    lv_calendar_set_highlighted_dates(page1_calendar, &today, 1);
    lv_calendar_add_header_dropdown(page1_calendar);
    static const char *years = "2026\n2027\n2028\n2029\n2030";
    lv_calendar_header_dropdown_set_year_list(page1_calendar, years);

    /* ---- 中部: 大字体时钟 ---- */
    lv_obj_t *clock_cont = lv_obj_create(page);
    lv_obj_set_size(clock_cont, 460, 90);
    lv_obj_set_pos(clock_cont, 330, 295);
    lv_obj_set_style_bg_color(clock_cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(clock_cont, 1, 0);
    lv_obj_set_style_border_color(clock_cont, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_radius(clock_cont, 10, 0);
    lv_obj_set_scrollbar_mode(clock_cont, LV_SCROLLBAR_MODE_OFF);

    time_label = lv_label_create(clock_cont);
    char time_buf[16];
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d:%02d",
             g_hour, g_minute, g_second);
    lv_label_set_text(time_label, time_buf);
    lv_obj_set_style_text_color(time_label, lv_color_hex(0x1565C0), 0);
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, 0);

    /* ---- 左下: 地点 (从高德API获取) ---- */
    lv_obj_t *loc_cont = lv_obj_create(page);
    lv_obj_set_size(loc_cont, 260, 36);
    lv_obj_set_pos(loc_cont, 15, 332);
    lv_obj_set_style_bg_color(loc_cont, lv_color_hex(0xE8F5E9), 0);
    lv_obj_set_style_border_width(loc_cont, 1, 0);
    lv_obj_set_style_border_color(loc_cont, lv_color_hex(0xA5D6A7), 0);
    lv_obj_set_style_radius(loc_cont, 8, 0);
    lv_obj_set_scrollbar_mode(loc_cont, LV_SCROLLBAR_MODE_OFF);

    location_label = lv_label_create(loc_cont);
    lv_label_set_text(location_label, g_location_str);
    lv_obj_set_style_text_color(location_label, lv_color_hex(0x2E7D32), 0);
    lv_obj_set_style_text_font(location_label, &hwzs, 0);
    lv_obj_center(location_label);

    /* ---- 底部: 打卡按钮 ---- */
    clock_btn = lv_button_create(page);
    lv_obj_set_size(clock_btn, 260, 70);
    lv_obj_set_pos(clock_btn, 520, 395);
    lv_obj_set_style_radius(clock_btn, 12, 0);
    lv_obj_set_style_shadow_width(clock_btn, 8, 0);
    lv_obj_set_style_shadow_color(clock_btn, lv_color_hex(0x999999), 0);
    lv_obj_add_event_cb(clock_btn, clock_btn_cb, LV_EVENT_CLICKED, NULL);

    clock_btn_label = lv_label_create(clock_btn);
    if (!g_today_clocked_in) {
        lv_label_set_text(clock_btn_label, "上班打卡");
        lv_obj_set_style_bg_color(clock_btn, lv_color_hex(0x2196F3), 0);
    } else if (!g_today_clocked_out) {
        lv_label_set_text(clock_btn_label, "下班打卡");
        lv_obj_set_style_bg_color(clock_btn, lv_color_hex(0xFF5722), 0);
    } else {
        lv_label_set_text(clock_btn_label, "今日已完成");
        lv_obj_set_style_bg_color(clock_btn, lv_color_hex(0x607D8B), 0);
    }
    lv_obj_set_style_text_color(clock_btn_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(clock_btn_label, &hwzs, 0);
    lv_obj_center(clock_btn_label);

    /* ---- 滑动提示 ---- */
    lv_obj_t *hint = lv_label_create(page);
    lv_label_set_text(hint, "< 滑动换页 >");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x90A4AE), 0);
    lv_obj_set_pos(hint, 340, 400);

    printf("[GUI] 页面1 (考勤打卡) 创建完成\n");
}

/*===========================================================================
 * 页面2: 考勤记录列表
 *===========================================================================*/
static void create_page_records(lv_obj_t *tv)
{
    lv_obj_t *page = lv_tileview_add_tile(tv, 1, 0,
                                          LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(page, lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);

    /* ---- 标题栏 ---- */
    lv_obj_t *title_bar = lv_obj_create(page);
    lv_obj_set_size(title_bar, 800, 42);
    lv_obj_set_pos(title_bar, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);
    lv_obj_set_style_radius(title_bar, 0, 0);
    lv_obj_set_scrollbar_mode(title_bar, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *title_text = lv_label_create(title_bar);
    lv_label_set_text(title_text, "考勤系统");
    lv_obj_set_style_text_color(title_text, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title_text, &hwzs, 0);
    lv_obj_center(title_text);

    /* ---- 页面标题 ---- */
    lv_obj_t *page_title = lv_label_create(page);
    lv_label_set_text(page_title, "考勤记录");
    lv_obj_set_style_text_color(page_title, lv_color_hex(0x37474F), 0);
    lv_obj_set_style_text_font(page_title, &hwzs, 0);
    lv_obj_set_pos(page_title, 20, 55);

    /* ---- 打卡数 ---- */
    record_count_label = lv_label_create(page);
    char count_buf[64];
    snprintf(count_buf, sizeof(count_buf), "打卡数: %d", g_record_count);
    lv_label_set_text(record_count_label, count_buf);
    lv_obj_set_style_text_color(record_count_label, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_text_font(record_count_label, &hwzs, 0);
    lv_obj_set_pos(record_count_label, 640, 55);

    /* ---- 分割线 ---- */
    lv_obj_t *div = lv_obj_create(page);
    lv_obj_set_size(div, 760, 2);
    lv_obj_set_pos(div, 20, 82);
    lv_obj_set_style_bg_color(div, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_border_width(div, 0, 0);
    lv_obj_set_scrollbar_mode(div, LV_SCROLLBAR_MODE_OFF);

    /* ---- 记录列表 ---- */
    record_list = lv_list_create(page);
    lv_obj_set_size(record_list, 760, 340);
    lv_obj_set_pos(record_list, 20, 90);
    lv_obj_set_style_bg_color(record_list, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(record_list, 1, 0);
    lv_obj_set_style_border_color(record_list, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_radius(record_list, 8, 0);

    /* 加载记录 */
    pthread_mutex_lock(&record_mutex);
    attendance_record_t *cur = g_record_head;
    int display_count = 0;
    while (cur && display_count < 50) {
        const char *type_str = (cur->type == CLOCK_IN)
                               ? " [上班]  " : " [下班]  ";
        char item_text[128];
        snprintf(item_text, sizeof(item_text), "%s      %s",
                 type_str, cur->timestamp);

        lv_obj_t *btn = lv_list_add_btn(record_list, NULL, item_text);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(btn, lv_color_hex(0x37474F), 0);
        lv_obj_set_style_text_font(btn, &hwzs, 0);
        lv_obj_set_style_border_side(btn, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(btn, lv_color_hex(0xEEEEEE), 0);
        lv_obj_set_style_border_width(btn, 1, 0);

        cur = cur->next;
        display_count++;
    }
    pthread_mutex_unlock(&record_mutex);

    if (display_count == 0) {
        lv_obj_t *empty_lbl = lv_label_create(page);
        lv_label_set_text(empty_lbl, "暂无考勤记录\n请到首页进行打卡");
        lv_obj_set_style_text_color(empty_lbl, lv_color_hex(0x90A4AE), 0);
        lv_obj_set_style_text_font(empty_lbl, &hwzs, 0);
        lv_obj_align(empty_lbl, LV_ALIGN_CENTER, 0, -20);
    }

    /* ---- 滑动提示 ---- */
    lv_obj_t *hint = lv_label_create(page);
    lv_label_set_text(hint, "< 滑动换页 >");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x90A4AE), 0);
    lv_obj_set_pos(hint, 340, 448);

    printf("[GUI] 页面2 (考勤记录) 创建完成, 显示%d条\n", display_count);
}

/*===========================================================================
 * 记录列表刷新
 *===========================================================================*/
static void refresh_records_cb(lv_event_t *e)
{
    (void)e;
    if (!record_list) return;

    lv_obj_clean(record_list);

    pthread_mutex_lock(&record_mutex);
    attendance_record_t *cur = g_record_head;
    int display_count = 0;
    while (cur && display_count < 50) {
        const char *type_str = (cur->type == CLOCK_IN)
                               ? " [上班]  " : " [下班]  ";
        char item_text[128];
        snprintf(item_text, sizeof(item_text), "%s      %s",
                 type_str, cur->timestamp);

        lv_obj_t *btn = lv_list_add_btn(record_list, NULL, item_text);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(btn, lv_color_hex(0x37474F), 0);
        lv_obj_set_style_text_font(btn, &hwzs, 0);
        lv_obj_set_style_border_side(btn, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(btn, lv_color_hex(0xEEEEEE), 0);
        lv_obj_set_style_border_width(btn, 1, 0);

        cur = cur->next;
        display_count++;
    }
    pthread_mutex_unlock(&record_mutex);

    if (record_count_label) {
        char buf[64];
        snprintf(buf, sizeof(buf), "打卡数: %d", g_record_count);
        lv_label_set_text(record_count_label, buf);
    }
}

/*===========================================================================
 * 页面3: 统计信息
 *===========================================================================*/
static void create_page_stats(lv_obj_t *tv)
{
    lv_obj_t *page = lv_tileview_add_tile(tv, 2, 0,
                                          LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(page, lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);

    /* ---- 标题栏 ---- */
    lv_obj_t *title_bar = lv_obj_create(page);
    lv_obj_set_size(title_bar, 800, 42);
    lv_obj_set_pos(title_bar, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);
    lv_obj_set_style_radius(title_bar, 0, 0);
    lv_obj_set_scrollbar_mode(title_bar, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *title_text = lv_label_create(title_bar);
    lv_label_set_text(title_text, "考勤系统");
    lv_obj_set_style_text_color(title_text, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title_text, &hwzs, 0);
    lv_obj_center(title_text);

    /* ---- 页面标题 ---- */
    lv_obj_t *page_title = lv_label_create(page);
    lv_label_set_text(page_title, "考勤统计");
    lv_obj_set_style_text_color(page_title, lv_color_hex(0x37474F), 0);
    lv_obj_set_style_text_font(page_title, &hwzs, 0);
    lv_obj_set_pos(page_title, 20, 55);

    /* ---- 获取统计数据 ---- */
    attendance_stats_t stats;
    attendance_get_stats(&stats);

    /* ---- 卡片1: 工作天数 ---- */
    lv_obj_t *card1 = lv_obj_create(page);
    lv_obj_set_size(card1, 230, 120);
    lv_obj_set_pos(card1, 20, 90);
    lv_obj_set_style_bg_color(card1, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(card1, 2, 0);
    lv_obj_set_style_border_color(card1, lv_color_hex(0x2196F3), 0);
    lv_obj_set_style_radius(card1, 12, 0);
    lv_obj_set_scrollbar_mode(card1, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *c1t = lv_label_create(card1);
    lv_label_set_text(c1t, "工作天数");
    lv_obj_set_style_text_color(c1t, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_text_font(c1t, &hwzs, 0);
    lv_obj_align(c1t, LV_ALIGN_TOP_MID, 0, 15);

    lv_obj_t *c1v = lv_label_create(card1);
    lv_label_set_text_fmt(c1v, "%d 天", stats.total_work_days);
    lv_obj_set_style_text_color(c1v, lv_color_hex(0x212121), 0);
    lv_obj_align(c1v, LV_ALIGN_CENTER, 0, 5);

    /* ---- 卡片2: 上班次数 ---- */
    lv_obj_t *card2 = lv_obj_create(page);
    lv_obj_set_size(card2, 230, 120);
    lv_obj_set_pos(card2, 275, 90);
    lv_obj_set_style_bg_color(card2, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(card2, 2, 0);
    lv_obj_set_style_border_color(card2, lv_color_hex(0x4CAF50), 0);
    lv_obj_set_style_radius(card2, 12, 0);
    lv_obj_set_scrollbar_mode(card2, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *c2t = lv_label_create(card2);
    lv_label_set_text(c2t, "上班打卡");
    lv_obj_set_style_text_color(c2t, lv_color_hex(0x388E3C), 0);
    lv_obj_set_style_text_font(c2t, &hwzs, 0);
    lv_obj_align(c2t, LV_ALIGN_TOP_MID, 0, 15);

    lv_obj_t *c2v = lv_label_create(card2);
    lv_label_set_text_fmt(c2v, "%d 次", stats.total_clock_in);
    lv_obj_set_style_text_color(c2v, lv_color_hex(0x212121), 0);
    lv_obj_align(c2v, LV_ALIGN_CENTER, 0, 5);

    /* ---- 卡片3: 下班次数 ---- */
    lv_obj_t *card3 = lv_obj_create(page);
    lv_obj_set_size(card3, 230, 120);
    lv_obj_set_pos(card3, 530, 90);
    lv_obj_set_style_bg_color(card3, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(card3, 2, 0);
    lv_obj_set_style_border_color(card3, lv_color_hex(0xFF5722), 0);
    lv_obj_set_style_radius(card3, 12, 0);
    lv_obj_set_scrollbar_mode(card3, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *c3t = lv_label_create(card3);
    lv_label_set_text(c3t, "下班打卡");
    lv_obj_set_style_text_color(c3t, lv_color_hex(0xD84315), 0);
    lv_obj_set_style_text_font(c3t, &hwzs, 0);
    lv_obj_align(c3t, LV_ALIGN_TOP_MID, 0, 15);

    lv_obj_t *c3v = lv_label_create(card3);
    lv_label_set_text_fmt(c3v, "%d 次", stats.total_clock_out);
    lv_obj_set_style_text_color(c3v, lv_color_hex(0x212121), 0);
    lv_obj_align(c3v, LV_ALIGN_CENTER, 0, 5);

    /* ---- 详细信息 ---- */
    lv_obj_t *detail_cont = lv_obj_create(page);
    lv_obj_set_size(detail_cont, 740, 160);
    lv_obj_set_pos(detail_cont, 20, 230);
    lv_obj_set_style_bg_color(detail_cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(detail_cont, 1, 0);
    lv_obj_set_style_border_color(detail_cont, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_radius(detail_cont, 10, 0);
    lv_obj_set_scrollbar_mode(detail_cont, LV_SCROLLBAR_MODE_OFF);

    char detail_text[512];
    snprintf(detail_text, sizeof(detail_text),
             "统计详情\n"
             "--------------------------------\n"
             "  最早到岗: %s          最晚离岗: %s\n"
             "  平均到岗: %s          平均离岗: %s\n"
             "--------------------------------\n"
             "  打卡完成率: %d%%  (%d/%d)",
             stats.earliest_in, stats.latest_out,
             stats.avg_in_time, stats.avg_out_time,
             (stats.total_clock_in > 0)
                ? (stats.total_clock_out * 100 / stats.total_clock_in) : 0,
             stats.total_clock_out, stats.total_clock_in);

    lv_obj_t *detail_label = lv_label_create(detail_cont);
    lv_label_set_text(detail_label, detail_text);
    lv_obj_set_style_text_color(detail_label, lv_color_hex(0x37474F), 0);
    lv_obj_set_style_text_font(detail_label, &hwzs, 0);
    lv_obj_set_pos(detail_label, 20, 15);

    /* ---- 滑动提示 ---- */
    lv_obj_t *hint = lv_label_create(page);
    lv_label_set_text(hint, "< 滑动换页 >");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x90A4AE), 0);
    lv_obj_set_pos(hint, 340, 448);

    printf("[GUI] 页面3 (统计信息) 创建完成\n");
}

/*===========================================================================
 * 信号处理
 *===========================================================================*/
static void signal_handler(int sig)
{
    printf("\n[SYSTEM] 收到信号 %d, 正在安全退出...\n", sig);
    g_running = 0;
}

/*===========================================================================
 * 系统初始化
 *===========================================================================*/
static int system_init(void)
{
    printf("\n");
    printf("==========================================\n");
    printf("   上下班考勤系统 v2.2\n");
    printf("   GEC6818 + LVGL + V4L2 + Amap\n");
    printf("==========================================\n\n");

    /* ---- 1. 同步原语 ---- */
    if (sem_init(&photo_sem, 0, 0) < 0) {
        perror("[SYSTEM] photo_sem 初始化失败");
        return -1;
    }
    if (sem_init(&photo_done_sem, 0, 0) < 0) {
        perror("[SYSTEM] photo_done_sem 初始化失败");
        sem_destroy(&photo_sem);
        return -1;
    }

    /* ---- 2. 帧缓冲区 ---- */
    g_frame_size   = CAM_WIDTH * CAM_HEIGHT * 2;
    g_frame_buffer = malloc(g_frame_size);
    g_argb_frame   = malloc(CAM_WIDTH * CAM_HEIGHT * sizeof(unsigned int));
    if (!g_frame_buffer || !g_argb_frame) {
        perror("[SYSTEM] 帧缓冲区分配失败");
        return -1;
    }

    /* ---- 3. 获取天气+地点+时间 (高德API) ---- */
    printf("[SYSTEM] 正在获取天气与地点信息...\n");
    if (weather_fetch() == 0) {
        /* 去掉province/city末尾的\n (原始extract_single_field会追加) */
        province[strcspn(province, "\n")] = '\0';
        city[strcspn(city, "\n")]     = '\0';

        /* 构造地点字符串 */
        snprintf(g_location_str, sizeof(g_location_str),
                 "地点: %s-%s", province, city);
        printf("[SYSTEM] %s\n", g_location_str);

        /* 用API时间同步系统时钟 */
        g_year   = weather_year;
        g_month  = weather_month;
        g_day    = weather_day;
        g_hour   = weather_hour_int;
        g_minute = weather_minute_int;
        g_second = weather_second_int;
        printf("[SYSTEM] 时间已同步: %d-%02d-%02d %02d:%02d:%02d\n",
               g_year, g_month, g_day, g_hour, g_minute, g_second);
    } else {
        printf("[SYSTEM] 天气获取失败, 使用本地时间\n");
        snprintf(g_location_str, sizeof(g_location_str),
                 "地点: 广东省-广州市");
        update_system_time();
    }

    /* ---- 4. 摄像头 ---- */
    if (camera_init() < 0) {
        fprintf(stderr, "[SYSTEM] 摄像头未就绪, 无预览模式运行\n");
        g_camera_ready = 0;
    } else {
        g_camera_ready = 1;
        printf("[SYSTEM] 摄像头就绪\n");
    }

    /* ---- 5. 考勤模块 ---- */
    if (attendance_init() < 0) {
        fprintf(stderr, "[SYSTEM] 考勤模块初始化警告\n");
    }

    /* ---- 6. LVGL ---- */
    lv_init();
    lv_linux_disp_init();
    lv_evdev_create(LV_INDEV_TYPE_POINTER, "/dev/input/event0");
    printf("[SYSTEM] 触摸屏: /dev/input/event0\n");

    printf("[SYSTEM] 系统初始化完成\n");
    return 0;
}

/*===========================================================================
 * 创建GUI
 *===========================================================================*/
static void create_gui(void)
{
    lv_obj_t *tv = lv_tileview_create(lv_screen_active());
    lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);

    create_page_attendance(tv);
    create_page_records(tv);
    create_page_stats(tv);

    lv_timer_create(clock_timer_cb,   1000, NULL);
    lv_timer_create(preview_timer_cb, 200,  NULL);

    printf("[GUI] 界面创建完成 (3页面)\n");
}

/*===========================================================================
 * 系统清理
 *===========================================================================*/
static void system_cleanup(void)
{
    printf("\n[SYSTEM] 正在清理资源...\n");
    attendance_release();
    camera_release();
    if (g_frame_buffer) { free(g_frame_buffer); g_frame_buffer = NULL; }
    if (g_argb_frame)   { free(g_argb_frame);   g_argb_frame   = NULL; }
    pthread_mutex_destroy(&frame_mutex);
    pthread_mutex_destroy(&record_mutex);
    pthread_mutex_destroy(&display_mutex);
    sem_destroy(&photo_sem);
    sem_destroy(&photo_done_sem);
    printf("[SYSTEM] 系统已安全退出\n");
}

/*===========================================================================
 * 主函数
 *===========================================================================*/
int main(int argc, char *argv[])
{
    pthread_t camera_thread;
    (void)argc; (void)argv;

    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    if (system_init() < 0) {
        fprintf(stderr, "[SYSTEM] 初始化失败!\n");
        return -1;
    }

    if (g_camera_ready) {
        if (pthread_create(&camera_thread, NULL,
                           camera_capture_thread, NULL) != 0) {
            perror("[SYSTEM] 摄像头线程创建失败");
            g_camera_ready = 0;
        } else {
            printf("[SYSTEM] 摄像头采集线程已启动\n");
        }
    }

    create_gui();

    printf("\n[SYSTEM] 进入主循环, Ctrl+C 退出\n");
    printf("==========================================\n\n");

    while (g_running) {
        lv_timer_handler();
        usleep(5000);
    }

    if (g_camera_ready) {
        printf("[SYSTEM] 等待摄像头线程退出...\n");
        pthread_join(camera_thread, NULL);
    }

    system_cleanup();
    return 0;
}
