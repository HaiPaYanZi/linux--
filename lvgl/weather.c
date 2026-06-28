/**
 * @file    weather.c
 * @brief   天气信息模块 - 高德地图API (原始验证版本)
 *
 * @details 完全保留原智能家居项目中验证通过的代码,
 *          socket → connect → send HTTP GET → recv → 解析JSON → 解析时间
 *          所有逻辑与原版一致, 仅做模块化封装。
 *
 *          高德天气API:
 *          - 服务: restapi.amap.com
 *          - 接口: /v3/weather/weatherInfo
 *          - Key:  eb9d08da1e825a7a6a14b15b2c744983
 *          - 城市: 440100 (广州市)
 */

#include "weather.h"

/*===========================================================================
 * 全局变量定义
 *===========================================================================*/

/** @brief 接收高德API响应的原始数据缓冲区 */
char weather_data[4096] = {0};

/** @brief 解析出的天气信息 */
char province[32]       = {0};
char city[32]           = {0};
char weather[32]        = {0};
char temperature[32]    = {0};
char humidity[32]       = {0};
char reporttime[32]     = {0};

/** @brief 从reporttime解析出的时间字符串分量 */
char time_year[10]   = {0};
char time_month[10]  = {0};
char time_day[10]    = {0};
char time_hour[10]   = {0};
char time_minute[10] = {0};
char time_second[10] = {0};

/** @brief 时间分量整数值 (供main.c读取, 用于时钟同步) */
uint32_t weather_year        = 2026;
uint32_t weather_month       = 6;
uint32_t weather_day         = 27;
int      weather_hour_int    = 0;
int      weather_minute_int  = 0;
int      weather_second_int  = 0;

/*===========================================================================
 * JSON字段提取 (原extract_single_field, 已验证)
 *===========================================================================*/

/**
 * @brief 从JSON字符串中提取指定字段的值
 * @details 原始验证过的实现, 查找 "\"key\":\"value\"" 模式
 */
int weather_extract_field(const char *json_data, const char *key,
                          char *value, int value_len)
{
    if(json_data == NULL || key == NULL || value == NULL || value_len <= 0) {
        return -1;
    }

    /* 构造要查找的键（如"\"city\":"） */
    char search_key[64] = {0};
    snprintf(search_key, sizeof(search_key), "\"%s\":", key);

    /* 查找键的位置 */
    char *key_pos = strstr(json_data, search_key);
    if(key_pos == NULL) {
        return -1;
    }

    /* 跳过键，定位到值的起始位置（跳过冒号和可能的空格） */
    char *value_start = key_pos + strlen(search_key);
    while(*value_start == ' ') value_start++;

    /* 处理字符串类型的值（高德天气返回的字段基本都是字符串） */
    if(*value_start == '"') {
        value_start++; /* 跳过开头的双引号 */
        char *value_end = strchr(value_start, '"'); /* 找结尾的双引号 */
        if(value_end == NULL) {
            return -1;
        }
        /* 复制值到输出缓冲区 */
        int copy_len = value_end - value_start;
        if(copy_len >= value_len) {
            copy_len = value_len - 1; /* 防止缓冲区溢出 */
        }
        strncpy(value, value_start, copy_len);
        value[copy_len] = '\0'; /* 确保字符串结尾 */
        /* 在结尾加'\n' (保持与原版一致) */
        strcat(value, "\n");

        return 0;
    }

    return -1;
}

/*===========================================================================
 * 时间解析 (原get_time, 已验证)
 *===========================================================================*/

/**
 * @brief 对reporttime字符串进行处理得到当前的时间
 * @details 原始验证过的实现, 解析 "YYYY-MM-DD HH:MM:SS" 格式
 */
void weather_parse_time(void)
{
    if(strlen(reporttime) >= 19 &&
       reporttime[4] == '-' && reporttime[7] == '-' &&
       reporttime[10] == ' ' &&
       reporttime[13] == ':' && reporttime[16] == ':') {

        /* 提取年份 (0-3) */
        strncpy(time_year, reporttime, 4);
        time_year[4] = '\0';

        /* 提取月份 (5-6) */
        strncpy(time_month, reporttime + 5, 2);
        time_month[2] = '\0';

        /* 提取日期 (8-9) */
        strncpy(time_day, reporttime + 8, 2);
        time_day[2] = '\0';

        /* 提取小时 (11-12) */
        strncpy(time_hour, reporttime + 11, 2);
        time_hour[2] = '\0';

        /* 提取分钟 (14-15) */
        strncpy(time_minute, reporttime + 14, 2);
        time_minute[2] = '\0';

        /* 提取秒 (17-18) */
        strncpy(time_second, reporttime + 17, 2);
        time_second[2] = '\0';

        /* 打印提取的时间信息 */
        printf("[WEATHER] 提取的时间信息：\n");
        printf("  年: %s\n", time_year);
        printf("  月: %s\n", time_month);
        printf("  日: %s\n", time_day);
        printf("  时: %s\n", time_hour);
        printf("  分: %s\n", time_minute);
        printf("  秒: %s\n", time_second);

        /* 转换为整数, 供main.c使用 */
        weather_year       = atoi(time_year);
        weather_month      = atoi(time_month);
        weather_day        = atoi(time_day);
        weather_hour_int   = atoi(time_hour);
        weather_minute_int = atoi(time_minute);
        weather_second_int = atoi(time_second);

    } else {
        printf("[WEATHER] 时间格式不符合要求，应为 YYYY-MM-DD HH:MM:SS\n");
        printf("[WEATHER] 当前reporttime值: %s\n", reporttime);
    }
}

/*===========================================================================
 * 天气数据获取 (原get_weather, 已验证)
 *===========================================================================*/

/**
 * @brief 从高德地图API获取天气与时间信息
 * @details 完全使用原始验证过的代码逻辑:
 *          socket → connect → send HTTP GET → recv → 解析 → 输出
 */
int weather_fetch(void)
{
    /* ---- 创建套接字 ---- */
    int socketfd = socket(AF_INET, SOCK_STREAM, 0);
    if(socketfd == -1) {
        perror("[WEATHER] socket create fail");
        return -1;
    } else {
        printf("[WEATHER] socket create success\n");
    }

    /* ---- 连接服务器 ---- */
    struct sockaddr_in server_addr = {0};
    server_addr.sin_family         = AF_INET;
    server_addr.sin_port           = htons(80);
    server_addr.sin_addr.s_addr    = inet_addr("106.11.28.33");

    int ret = connect(socketfd, (struct sockaddr *)&server_addr,
                      sizeof(server_addr));
    if(ret == -1) {
        perror("[WEATHER] connect fail");
        close(socketfd);
        return -1;
    } else {
        printf("[WEATHER] connect success\n");
    }

    /* ---- 发送HTTP GET报文 ---- */
    char *msg = "GET /v3/weather/weatherInfo"
                "?key=eb9d08da1e825a7a6a14b15b2c744983"
                "&city=440100 HTTP/1.1\r\n"
                "Host:restapi.amap.com\r\n"
                "\r\n";
    send(socketfd, msg, strlen(msg), 0);
    printf("[WEATHER] 请求已发送\n");

    /* ---- 接收响应报文 ---- */
    printf("[WEATHER] 等待接收响应...\n");
    recv(socketfd, weather_data, sizeof(weather_data), 0);
    close(socketfd);

    /* ---- 输出原始数据 ---- */
    printf("\n");
    printf("╔══════════════════════════════════════════╗\n");
    printf("║       高德地图API - 原始响应               ║\n");
    printf("╠══════════════════════════════════════════╣\n");
    printf("║  %-38s ║\n", "");
    printf("data = %s\n", weather_data);
    printf("║                                            ║\n");
    printf("╚══════════════════════════════════════════╝\n");
    printf("\n");

    /* ---- 提取各个字段 ---- */
    printf("[WEATHER] 解析结果:\n");

    if(weather_extract_field(weather_data, "province",
                              province, sizeof(province)) == 0) {
        printf("  省份: %s", province);
    } else {
        printf("  省份: [解析失败]\n");
    }

    if(weather_extract_field(weather_data, "city",
                              city, sizeof(city)) == 0) {
        printf("  城市: %s", city);
    } else {
        printf("  城市: [解析失败]\n");
    }

    if(weather_extract_field(weather_data, "weather",
                              weather, sizeof(weather)) == 0) {
        printf("  天气: %s", weather);
    } else {
        printf("  天气: [解析失败]\n");
    }

    if(weather_extract_field(weather_data, "temperature",
                              temperature, sizeof(temperature)) == 0) {
        printf("  温度: %s", temperature);
    } else {
        printf("  温度: [解析失败]\n");
    }

    if(weather_extract_field(weather_data, "humidity",
                              humidity, sizeof(humidity)) == 0) {
        printf("  湿度: %s", humidity);
    } else {
        printf("  湿度: [解析失败]\n");
    }

    if(weather_extract_field(weather_data, "reporttime",
                              reporttime, sizeof(reporttime)) == 0) {
        printf("  时间: %s", reporttime);
    } else {
        printf("  时间: [解析失败]\n");
    }

    /* ---- 解析时间 ---- */
    weather_parse_time();

    printf("[WEATHER] 天气数据获取完成\n");
    return 0;
}
