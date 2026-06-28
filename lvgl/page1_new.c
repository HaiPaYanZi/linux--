#include "lvgl/lvgl.h"
#include "lvgl/demos/lv_demos.h"
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>

#include "stdio.h"
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <string.h>

#include <sys/ioctl.h>

#include <sys/types.h>
#include <sys/socket.h>

// LED控制宏定义
#define TEST_MAGIC 'x'
#define LED1 _IO(TEST_MAGIC, 0)
#define LED2 _IO(TEST_MAGIC, 1)
#define LED3 _IO(TEST_MAGIC, 2)
#define LED4 _IO(TEST_MAGIC, 3)

void get_weather(void);

static const char * getenv_default(const char * name, const char * dflt)
{
    return getenv(name) ?: dflt;
}

#if LV_USE_LINUX_FBDEV
static void lv_linux_disp_init(void)
{
    const char * device = getenv_default("LV_LINUX_FBDEV_DEVICE", "/dev/fb0");
    lv_display_t * disp = lv_linux_fbdev_create();

    lv_linux_fbdev_set_file(disp, device);
}
#elif LV_USE_LINUX_DRM
static void lv_linux_disp_init(void)
{
    const char * device = getenv_default("LV_LINUX_DRM_CARD", "/dev/dri/card0");
    lv_display_t * disp = lv_linux_drm_create();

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
#error Unsupported configuration
#endif

lv_obj_t * led1 = NULL;
int ledfd;

/*weather_data用来保存即将接收到的响应数据*/
char weather_data[4096] = {0};

char location[100]      = "地点:"; // 初始化基础字符串
char weather_info[100]  = "天气:";
char temp_info[100]     = "温度:";
char humidity_info[100] = "湿度:";
char city[32]           = {0};
char weather[32]        = {0};
char temperature[32]    = {0};
char humidity[32]       = {0};

/*创建图片名称数组*/     // 用于图片循环播放
LV_IMG_DECLARE(tupian1); // tupian1是图片资源的名称
LV_IMG_DECLARE(tupian2);
LV_IMG_DECLARE(tupian3);
lv_image_dsc_t * images[] = {&tupian1, &tupian2, &tupian3}; // 图片数组

/*获取天气*/
void get_weather(void)
{
    /*创建套接字*/
    int socketfd = socket(AF_INET, SOCK_STREAM, 0);
    if(socketfd == -1) {
        perror("socket create fail");

    } else
        printf("socket create success \n");

    /*连接服务器*/
    struct sockaddr_in server_addr = {0};     // 服务器地址结构体 //保存服务器ip地址与端口
    server_addr.sin_family         = AF_INET; // 使用ipv4协议
    server_addr.sin_port =
        htons(80); // 服务器端口号 80端口是http协议的端口号//hosts函数用于将主机字节序转换为网络字节序(大端存储)
    server_addr.sin_addr.s_addr = inet_addr("106.11.28.33"); // 服务器IP地址ping restapi.amap.com 得到高德的ip地址

    int ret = connect(socketfd, (struct sockaddr *)&server_addr, sizeof(server_addr));
    if(ret == -1) {
        perror("connect fail \n");
    } else
        printf("connect success \n");
    /*发送报文*/
    char * msg = "GET /v3/weather/weatherInfo?key=eb9d08da1e825a7a6a14b15b2c744983&city=440100 HTTP/1.1\r\n"
                 "Host:restapi.amap.com\r\n"
                 "\r\n";
    send(socketfd, msg, strlen(msg), 0);

    /*接收响应报文*/
    recv(socketfd, weather_data, sizeof(weather_data), 0);

    printf("data = %s\n", weather_data);
    // 提取单个字段示例

    if(extract_single_field(weather_data, "city", city, sizeof(city)) == 0) {
        printf("城市：%s\n", city);
    }
    if(extract_single_field(weather_data, "weather", weather, sizeof(weather)) == 0) {
        printf("天气：%s\n", weather);
    }
    if(extract_single_field(weather_data, "temperature", temperature, sizeof(temperature)) == 0) {
        printf("温度：%s\n", temperature);
    }
    if(extract_single_field(weather_data, "humidity", humidity, sizeof(humidity)) == 0) {
        printf("湿度：%s\n", humidity);
    }
}

int extract_single_field(const char * json_data, const char * key, char * value, int value_len)
{
    if(json_data == NULL || key == NULL || value == NULL || value_len <= 0) {
        return -1;
    }

    // 构造要查找的键（如"\"city\":"）
    char search_key[64] = {0};
    snprintf(search_key, sizeof(search_key), "\"%s\":", key);

    // 查找键的位置
    char * key_pos = strstr(json_data, search_key);
    if(key_pos == NULL) {
        return -1;
    }

    // 跳过键，定位到值的起始位置（跳过冒号和可能的空格）
    char * value_start = key_pos + strlen(search_key);
    while(*value_start == ' ') value_start++;

    // 处理字符串类型的值（高德天气返回的字段基本都是字符串）
    if(*value_start == '"') {
        value_start++;                               // 跳过开头的双引号
        char * value_end = strchr(value_start, '"'); // 找结尾的双引号
        if(value_end == NULL) {
            return -1;
        }
        // 复制值到输出缓冲区
        int copy_len = value_end - value_start;
        if(copy_len >= value_len) {
            copy_len = value_len - 1; // 防止缓冲区溢出
        }
        strncpy(value, value_start, copy_len);

        value[copy_len] = '\0'; // 确保字符串结尾
        // 在结尾加'\n'
        strcat(value, "\n"); // strcat函数用于将两个字符串连接起来

        return 0;
    }

    return -1;
}

// 定义物理LED设备文件描述符
// int led_fd = -1;
// 定义物理LED状态（0=关，1=开）
int led_state = 0;

// 物理LED控制函数（使用ioctl控制）
void physical_led_on(void)
{
    if(ledfd >= 0) {
        // 使用ioctl控制LED，参数为0表示开灯
        ioctl(ledfd, LED1, 0);
        ioctl(ledfd, LED2, 0);
        ioctl(ledfd, LED3, 0);
        ioctl(ledfd, LED4, 0);
        led_state = 1;
        printf("Physical LED ON\n");
    }
}

void physical_led_off(void)
{
    if(ledfd >= 0) {
        // 使用ioctl控制LED，参数为1表示关灯
        ioctl(ledfd, LED1, 1);
        ioctl(ledfd, LED2, 1);
        ioctl(ledfd, LED3, 1);
        ioctl(ledfd, LED4, 1);
        led_state = 0;
        printf("Physical LED OFF\n");
    }
}

void physical_led_toggle(void)
{
    if(led_state == 0) {
        physical_led_on();
    } else {
        physical_led_off();
    }
}

// 室内温度调整回调函数
static void temp_inc_cb(lv_event_t * e)
{
    lv_obj_t * label = lv_event_get_user_data(e);
    static int temp  = 22;
    temp++;
    lv_label_set_text_fmt(label, "%d°C", temp);
}

static void temp_dec_cb(lv_event_t * e)
{
    lv_obj_t * label = lv_event_get_user_data(e);
    static int temp  = 22;
    if(temp > 16) temp--; // 最低温度限制为16度
    lv_label_set_text_fmt(label, "%d°C", temp);
}

// 出门按钮回调函数
static void go_out_btn_cb(lv_event_t * e)
{
    // 点击出门按钮时的操作
    printf("出门按钮被点击\n");
    // 可以在这里添加出门相关的操作，比如记录出门时间等
}

int main(void)
{
    /*获取天气*/
    get_weather();

    /*可读可写打开文件1.txt*/
    // ledfd是文件描述符，是操作文件的接口
    ledfd = open("/dev/Led", O_RDWR);
    // 打开或关闭LED
    if(ledfd == -1) {
        perror("Failed to open /dev/Led");
        return;
    } else
        printf("open /dev/Led success \n");
    // fd是文件描述符，是操作文件的接口
    int fd = open("/dev/IIC_drv", O_RDWR);
    if(fd == -1) {
        printf("open file failed\n");
        perror("open error");
    } else {
        printf("open file success\n");
    }

    lv_init();

    /*Linux display device init*/
    lv_linux_disp_init();

    /*开启触摸*/
    lv_evdev_create(LV_INDEV_TYPE_POINTER, "/dev/input/event0");

    /* 创建视图*/
    // 创建视图，并将视图放在LCD的活动屏幕上
    // tv用于保存要创建的组件
    lv_obj_t * tv = lv_tileview_create(lv_screen_active());

    /**************页面1********************* */
    /*往视图中添加页面1*/
    lv_obj_t * yemian1 = lv_tileview_add_tile(tv, 0, 0, LV_DIR_ALL); // 添加第一个页面，位于(0,0)

    /*背景图片显示*/
    LV_IMG_DECLARE(tupian2); // tupian2是图片资源的名称
    /*创建图片组件*/         /*创建图片组件*/
    lv_obj_t * image2 = lv_image_create(yemian1);
    /*指定图片源*/
    lv_image_set_src(image2, &tupian2); // &tupian2是图片资源的地址 //将图片放到图片组件中
    /*图片的缩放*/
    lv_image_set_scale(image2, 125); // 255表示不缩放 小于255表示缩小 大于255表示放大

    /*图片组件的大小设置*/
    lv_obj_set_size(image2, 800, 480);

    /*声明字库*/
    LV_FONT_DECLARE(hwzs); // 声明字体资源

    /*页面一，左上角创建日历*/
    lv_obj_t * calendar = lv_calendar_create(yemian1);
    /*配置大小与位置*/
    lv_obj_set_size(calendar, 200, 200);
    lv_obj_set_pos(calendar, 20, 20);

    /*设置今天的日期*/
    uint32_t year  = 2026;
    uint32_t month = 3;
    uint32_t day   = 22;
    lv_calendar_set_today_date(calendar, year, month, day);
    /*显示年份与月份*/
    lv_calendar_set_showed_date(calendar, year, month);
    /*添加下拉菜单头*/
    lv_calendar_add_header_dropdown(calendar);
    //  年份自定义列表
    static const char * years = "2026\n2027\n2028\n2029";
    lv_calendar_header_dropdown_set_year_list(calendar, years); // 配置到日历组件中

    /*配置日期的高亮 - 只高亮今天的日期*/
    lv_calendar_date_t highlighted_dates[] = {
        {2026, 3, 22}, // 今天的日期
    };
    lv_calendar_set_highlighted_dates(calendar, highlighted_dates, 1);

    /*日历右侧的温度、湿度、天气三个小长方形*/
    // 温度容器
    lv_obj_t * temp_cont = lv_obj_create(yemian1);
    lv_obj_set_size(temp_cont, 100, 60);
    lv_obj_set_pos(temp_cont, 240, 20);
    lv_obj_set_style_bg_color(temp_cont, lv_color_hex(0x3498DB), 0);
    lv_obj_set_style_border_color(temp_cont, lv_color_hex(0x2980B9), 0);
    lv_obj_set_style_border_width(temp_cont, 2, 0);
    lv_obj_set_style_radius(temp_cont, 10, 0);

    // 温度标签
    lv_obj_t * temp_label = lv_label_create(yemian1);
    lv_label_set_text(temp_label, "温度");
    lv_obj_set_style_text_color(temp_label, lv_color_hex(0x2C3E50), 0);
    lv_obj_set_style_text_font(temp_label, &hwzs, 0);
    lv_obj_align(temp_label, LV_ALIGN_TOP_LEFT, 240, -10);

    // 温度值
    lv_obj_t * temp_value = lv_label_create(temp_cont);
    // 使用从API获取的温度信息
    strcat(temp_info, temperature);
    lv_label_set_text(temp_value, temp_info);
    lv_obj_set_style_text_color(temp_value, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(temp_value, &hwzs, 0);
    lv_obj_center(temp_value);

    // 湿度容器
    lv_obj_t * humidity_cont = lv_obj_create(yemian1);
    lv_obj_set_size(humidity_cont, 100, 60);
    lv_obj_set_pos(humidity_cont, 350, 20);
    lv_obj_set_style_bg_color(humidity_cont, lv_color_hex(0x2ECC71), 0);
    lv_obj_set_style_border_color(humidity_cont, lv_color_hex(0x27AE60), 0);
    lv_obj_set_style_border_width(humidity_cont, 2, 0);
    lv_obj_set_style_radius(humidity_cont, 10, 0);

    // 湿度标签
    lv_obj_t * humidity_label = lv_label_create(yemian1);
    lv_label_set_text(humidity_label, "湿度");
    lv_obj_set_style_text_color(humidity_label, lv_color_hex(0x2C3E50), 0);
    lv_obj_set_style_text_font(humidity_label, &hwzs, 0);
    lv_obj_align(humidity_label, LV_ALIGN_TOP_LEFT, 350, -10);

    // 湿度值
    lv_obj_t * humidity_value = lv_label_create(humidity_cont);
    // 使用从API获取的湿度信息
    strcat(humidity_info, humidity);
    lv_label_set_text(humidity_value, humidity_info);
    lv_obj_set_style_text_color(humidity_value, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(humidity_value, &hwzs, 0);
    lv_obj_center(humidity_value);

    // 天气容器
    lv_obj_t * weather_cont = lv_obj_create(yemian1);
    lv_obj_set_size(weather_cont, 100, 60);
    lv_obj_set_pos(weather_cont, 460, 20);
    lv_obj_set_style_bg_color(weather_cont, lv_color_hex(0xF39C12), 0);
    lv_obj_set_style_border_color(weather_cont, lv_color_hex(0xE67E22), 0);
    lv_obj_set_style_border_width(weather_cont, 2, 0);
    lv_obj_set_style_radius(weather_cont, 10, 0);

    // 天气标签
    lv_obj_t * weather_label = lv_label_create(yemian1);
    lv_label_set_text(weather_label, "天气");
    lv_obj_set_style_text_color(weather_label, lv_color_hex(0x2C3E50), 0);
    lv_obj_set_style_text_font(weather_label, &hwzs, 0);
    lv_obj_align(weather_label, LV_ALIGN_TOP_LEFT, 460, -10);

    // 天气值
    lv_obj_t * weather_value = lv_label_create(weather_cont);
    // 使用从API获取的天气信息
    strcat(weather_info, weather);
    lv_label_set_text(weather_value, weather_info);
    lv_obj_set_style_text_color(weather_value, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(weather_value, &hwzs, 0);
    lv_obj_center(weather_value);

    /*时分秒显示（大字体，冒号分隔）*/
    lv_obj_t * time_cont = lv_obj_create(yemian1);
    lv_obj_set_size(time_cont, 300, 80);
    lv_obj_set_pos(time_cont, 240, 100);
    lv_obj_set_style_bg_color(time_cont, lv_color_hex(0x34495E), 0);
    lv_obj_set_style_border_color(time_cont, lv_color_hex(0x2C3E50), 0);
    lv_obj_set_style_border_width(time_cont, 2, 0);
    lv_obj_set_style_radius(time_cont, 10, 0);

    lv_obj_t * time_label = lv_label_create(time_cont);
    lv_label_set_text(time_label, "12:34:56");
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(time_label, &hwzs, 0);
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0); // 大字体
    lv_obj_center(time_label);

    /*时分秒右侧的室内温度显示（带温度计图标和加减按钮）*/
    // 室内温度容器
    lv_obj_t * indoor_temp_cont = lv_obj_create(yemian1);
    lv_obj_set_size(indoor_temp_cont, 200, 80);
    lv_obj_set_pos(indoor_temp_cont, 550, 100);
    lv_obj_set_style_bg_color(indoor_temp_cont, lv_color_hex(0x9B59B6), 0);
    lv_obj_set_style_border_color(indoor_temp_cont, lv_color_hex(0x8E44AD), 0);
    lv_obj_set_style_border_width(indoor_temp_cont, 2, 0);
    lv_obj_set_style_radius(indoor_temp_cont, 10, 0);

    // 温度计图标
    lv_obj_t * temp_icon = lv_label_create(indoor_temp_cont);
    lv_label_set_text(temp_icon, LV_SYMBOL_CALL); // 使用电话图标代替温度计图标
    lv_obj_set_style_text_color(temp_icon, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(temp_icon, LV_ALIGN_LEFT_MID, 10, 0);

    // 室内温度值
    lv_obj_t * indoor_temp_value = lv_label_create(indoor_temp_cont);
    lv_label_set_text(indoor_temp_value, "22°C");
    lv_obj_set_style_text_color(indoor_temp_value, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(indoor_temp_value, &hwzs, 0);
    lv_obj_align(indoor_temp_value, LV_ALIGN_CENTER, 0, 0);

    // 减温度按钮
    lv_obj_t * temp_dec_btn = lv_button_create(indoor_temp_cont);
    lv_obj_set_size(temp_dec_btn, 40, 40);
    iua lv_obj_align(temp_dec_btn, LV_ALIGN_RIGHT_MID, -50, 0);
    lv_obj_set_style_bg_color(temp_dec_btn, lv_color_hex(0xE74C3C), 0);
    lv_obj_add_event_cb(temp_dec_btn, temp_dec_cb, LV_EVENT_CLICKED, indoor_temp_value);

    lv_obj_t * temp_dec_label = lv_label_create(temp_dec_btn);
    lv_label_set_text(temp_dec_label, LV_SYMBOL_MINUS);
    lv_obj_center(temp_dec_label);

    // 加温度按钮
    lv_obj_t * temp_inc_btn = lv_button_create(indoor_temp_cont);
    lv_obj_set_size(temp_inc_btn, 40, 40);
    lv_obj_align(temp_inc_btn, LV_ALIGN_RIGHT_MID, -5, 0);
    lv_obj_set_style_bg_color(temp_inc_btn, lv_color_hex(0x2ECC71), 0);
    lv_obj_add_event_cb(temp_inc_btn, temp_inc_cb, LV_EVENT_CLICKED, indoor_temp_value);

    lv_obj_t * temp_inc_label = lv_label_create(temp_inc_btn);
    lv_label_set_text(temp_inc_label, LV_SYMBOL_PLUS);
    lv_obj_center(temp_inc_label);

    /*日历下方的地点显示（省/市/区）*/
    lv_obj_t * location_cont = lv_obj_create(yemian1);
    lv_obj_set_size(location_cont, 200, 50);
    lv_obj_set_pos(location_cont, 20, 230);
    lv_obj_set_style_bg_color(location_cont, lv_color_hex(0x1ABC9C), 0);
    lv_obj_set_style_border_color(location_cont, lv_color_hex(0x16A085), 0);
    lv_obj_set_style_border_width(location_cont, 2, 0);
    lv_obj_set_style_radius(location_cont, 10, 0);

    lv_obj_t * location_label = lv_label_create(location_cont);
    // 使用之前获取的城市信息
    strcat(location, city);
    lv_label_set_text(location_label, location);
    lv_obj_set_style_text_color(location_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(location_label, &hwzs, 0);
    lv_obj_center(location_label);

    /*页面底部中间的出门按钮*/
    lv_obj_t * go_out_btn = lv_button_create(yemian1);
    lv_obj_set_size(go_out_btn, 150, 60);
    lv_obj_align(go_out_btn, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_color(go_out_btn, lv_color_hex(0xE74C3C), 0);
    lv_obj_set_style_radius(go_out_btn, 30, 0);
    lv_obj_add_event_cb(go_out_btn, go_out_btn_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t * go_out_label = lv_label_create(go_out_btn);
    lv_label_set_text(go_out_label, "出门");
    lv_obj_set_style_text_color(go_out_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(go_out_label, &hwzs, 0);
    lv_obj_center(go_out_label);

    /******************页面1  end********************* */

    // 让4盏灯全灭
    ioctl(ledfd, LED1, 1);
    ioctl(ledfd, LED2, 1);
    ioctl(ledfd, LED3, 1);
    ioctl(ledfd, LED4, 1);
    int x = 0;
    while(1) {
        lv_timer_handler();
        usleep(5000); // 5ms
    }
    return 0;
}