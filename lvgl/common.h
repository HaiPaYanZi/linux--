/**
 * @file    common.h
 * @brief   上下班考勤系统 - 公共定义与全局同步原语
 * @note    本文件包含所有模块共享的数据结构、宏定义、
 *           互斥锁、信号量、条件变量等线程同步机制。
 *
 * 线程架构:
 *   - 主线程(GUI):     LVGL事件循环 + 界面更新
 *   - 摄像头采集线程:   V4L2视频帧采集 + YUYV→ARGB转换
 *   - 考勤处理线程:     打卡记录读写 + 文件持久化
 *   - LVGL定时器:      时钟更新 / 进度条更新
 *
 * 同步机制:
 *   - frame_mutex:     保护摄像头帧缓冲区
 *   - record_mutex:    保护考勤记录链表
 *   - display_mutex:   保护LCD显示缓冲区(共享帧缓冲)
 *   - photo_sem:       通知摄像头线程保存当前帧为打卡照片
 *   - photo_done_sem:  通知主线程照片保存完成
 */

#ifndef __COMMON_H__
#define __COMMON_H__

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/select.h>
#include <linux/videodev2.h>
#include <linux/fb.h>
#include <pthread.h>
#include <semaphore.h>
#include <errno.h>
#include <time.h>
#include <signal.h>

/*===========================================================================
 * 设备节点定义
 *===========================================================================*/
#define CAMERA_DEV      "/dev/video7"   /**< 摄像头V4L2设备节点 */
#define LCD_DEV         "/dev/fb0"      /**< LCD帧缓冲设备节点 */
#define TOUCH_DEV       "/dev/input/event0"  /**< 触摸屏输入事件节点 */
#define LED_DEV         "/dev/Led"      /**< LED控制设备节点 */

/*===========================================================================
 * 显示参数定义
 *===========================================================================*/
#define LCD_WIDTH       800             /**< LCD屏幕宽度 (像素) */
#define LCD_HEIGHT      480             /**< LCD屏幕高度 (像素) */
#define CAM_WIDTH       640             /**< 摄像头采集宽度 */
#define CAM_HEIGHT      480             /**< 摄像头采集高度 */
#define CAM_PREVIEW_W   320             /**< 摄像头预览区域宽度 */
#define CAM_PREVIEW_H   240             /**< 摄像头预览区域高度 */

/*===========================================================================
 * V4L2缓冲区配置
 *===========================================================================*/
#define BUFFER_COUNT    4               /**< V4L2视频缓冲区数量 */

/*===========================================================================
 * 考勤记录配置
 *===========================================================================*/
#define MAX_RECORDS     100             /**< 最大考勤记录数 */
#define RECORD_FILE     "/root/attendance_records.txt"  /**< 考勤记录持久化文件 */
#define PHOTO_DIR       "/root/attendance_photos/"       /**< 打卡照片保存目录 */
#define MAX_RECORD_STR  64              /**< 每条记录字符串最大长度 */

/*===========================================================================
 * 数据结构定义
 *===========================================================================*/

/**
 * @brief V4L2视频缓冲区结构体
 * 用于内存映射方式访问摄像头数据
 */
typedef struct {
    void   *start;      /**< 缓冲区起始虚拟地址 */
    size_t  length;     /**< 缓冲区长度(字节) */
} camera_buffer_t;

/**
 * @brief 打卡类型枚举
 */
typedef enum {
    CLOCK_IN  = 0,      /**< 上班打卡 */
    CLOCK_OUT = 1       /**< 下班打卡 */
} clock_type_t;

/**
 * @brief 考勤记录结构体
 * 每条记录包含一次打卡的完整信息
 */
typedef struct attendance_record {
    clock_type_t type;              /**< 打卡类型: 上班/下班 */
    char         timestamp[32];     /**< 打卡时间戳 "YYYY-MM-DD HH:MM:SS" */
    char         photo_path[128];   /**< 打卡照片文件路径 */
    struct attendance_record *next; /**< 链表指针: 下一条记录 */
} attendance_record_t;

/**
 * @brief 考勤统计信息结构体
 */
typedef struct {
    int total_work_days;        /**< 总工作天数 */
    int total_clock_in;         /**< 总上班打卡次数 */
    int total_clock_out;        /**< 总下班打卡次数 */
    char earliest_in[32];       /**< 最早到岗时间 */
    char latest_out[32];        /**< 最晚离岗时间 */
    char avg_in_time[16];       /**< 平均到岗时间 */
    char avg_out_time[16];      /**< 平均离岗时间 */
} attendance_stats_t;

/*===========================================================================
 * 全局同步原语声明 (extern)
 *===========================================================================*/

/** @brief 保护摄像头帧缓冲区的互斥锁 (摄像头线程↔主线程) */
extern pthread_mutex_t  frame_mutex;

/** @brief 保护考勤记录链表的互斥锁 (考勤线程↔主线程) */
extern pthread_mutex_t  record_mutex;

/** @brief 保护LCD显示缓冲区的互斥锁 */
extern pthread_mutex_t  display_mutex;

/** @brief 通知摄像头线程拍照的信号量 */
extern sem_t            photo_sem;

/** @brief 通知主线程拍照完成的信号量 */
extern sem_t            photo_done_sem;

/** @brief 程序运行标志 (0=退出, 1=运行) */
extern volatile int     g_running;

/** @brief 摄像头是否已初始化的标志 */
extern volatile int     g_camera_ready;

/*===========================================================================
 * 全局共享数据缓冲区声明 (extern)
 *===========================================================================*/

/** @brief 当前摄像头帧数据 (YUYV格式原始数据) */
extern unsigned char   *g_frame_buffer;

/** @brief 转换后的ARGB帧数据 (用于LCD显示/照片保存) */
extern unsigned int    *g_argb_frame;

/** @brief 帧缓冲区大小 */
extern size_t           g_frame_size;

/** @brief 当前帧的时间戳 */
extern char             g_current_time_str[32];

/** @brief 考勤记录链表头指针 */
extern attendance_record_t *g_record_head;

/** @brief 当前记录总数 */
extern int              g_record_count;

/** @brief 当前系统时间 (由定时器更新) */
extern int              g_hour;
extern int              g_minute;
extern int              g_second;
extern int              g_year;
extern int              g_month;
extern int              g_day;

/** @brief 今日是否已上班打卡 */
extern volatile int     g_today_clocked_in;

/** @brief 今日是否已下班打卡 */
extern volatile int     g_today_clocked_out;

/*===========================================================================
 * 工具函数声明
 *===========================================================================*/

/**
 * @brief 获取当前时间字符串
 * @param buf    输出缓冲区
 * @param size   缓冲区大小
 * @param fmt    时间格式 (如 "%Y-%m-%d %H:%M:%S")
 */
void get_current_time_str(char *buf, size_t size, const char *fmt);

/**
 * @brief 安全字符串复制 (带截断保护)
 */
void safe_strcpy(char *dst, const char *src, size_t max_len);

#endif /* __COMMON_H__ */
