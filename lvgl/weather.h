/**
 * @file    weather.h
 * @brief   天气信息模块 - 高德地图API (原始验证版本)
 *
 * @note    完全使用原智能家居项目中验证通过的代码,
 *          仅做模块化封装, 不改变核心逻辑。
 *          通过HTTP Socket请求高德天气API获取:
 *          省份/城市/天气/温度/湿度/时间 等信息。
 */

#ifndef __WEATHER_H__
#define __WEATHER_H__

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <stdint.h>

/*===========================================================================
 * 天气全局变量 (extern, 供main.c使用)
 *===========================================================================*/

/** @brief 天气原始响应数据缓冲区 */
extern char weather_data[4096];

/** @brief 解析后的天气字段 */
extern char province[32];
extern char city[32];
extern char weather[32];
extern char temperature[32];
extern char humidity[32];
extern char reporttime[32];

/** @brief 从reporttime解析出的时间分量字符串 */
extern char time_year[10];
extern char time_month[10];
extern char time_day[10];
extern char time_hour[10];
extern char time_minute[10];
extern char time_second[10];

/** @brief 时间分量整数值 */
extern uint32_t weather_year;
extern uint32_t weather_month;
extern uint32_t weather_day;
extern int      weather_hour_int;
extern int      weather_minute_int;
extern int      weather_second_int;

/*===========================================================================
 * API函数声明
 *===========================================================================*/

/**
 * @brief 从高德地图API获取天气与时间信息
 * @details 完全保留原始验证过的代码逻辑:
 *          socket → connect → send HTTP GET → recv → 解析JSON → 解析时间
 *          所有结果存入上述全局变量中。
 * @return  成功返回0, 失败返回-1
 */
int weather_fetch(void);

/**
 * @brief JSON字段提取 (原始extract_single_field函数)
 * @param json_data  JSON字符串
 * @param key        字段名
 * @param value      输出缓冲区
 * @param value_len  缓冲区大小
 * @return  0=成功, -1=失败
 */
int weather_extract_field(const char *json_data, const char *key,
                          char *value, int value_len);

/**
 * @brief 从reporttime解析时间各分量 (原始get_time函数)
 * @details 解析 "YYYY-MM-DD HH:MM:SS" 格式,
 *          结果存入 time_year/month/day/hour/minute/second 全局变量
 */
void weather_parse_time(void);

#endif /* __WEATHER_H__ */
