/**
 * @file    attendance.c
 * @brief   考勤管理模块实现
 *
 * @details 本模块管理所有考勤记录的增删查改与持久化。
 *
 * 数据结构:
 *  - 考勤记录采用单向链表存储 (g_record_head为头指针)
 *  - 新记录插入链表头部 (最新记录在index=0位置)
 *  - 所有链表操作由record_mutex互斥锁保护
 *
 * 文件持久化:
 *  - 记录文件: RECORD_FILE (/root/attendance_records.txt)
 *  - 格式:     "类型|时间戳|照片路径" (每行一条)
 *  - 类型:     "IN"=上班, "OUT"=下班
 *  - 写入方式: 追加模式(每次打卡追加)
 *  - 加载方式: 启动时全部读入内存链表
 *
 * 拍照流程 (与摄像头线程协作):
 *  主线程                         摄像头线程
 *    │                               │
 *    ├─ sem_post(photo_sem) ────────→├─ sem_trywait检测到请求
 *    │                               ├─ 保存当前帧为BMP
 *    │                               ├─ sem_post(photo_done_sem)
 *    ├─ sem_wait(photo_done_sem) ←──┤
 *    ├─ 获取照片路径                  │
 *    ├─ 创建考勤记录                  │
 *    └─ 写入文件                     │
 *
 * @author  考勤系统项目组
 * @date    2026
 */

#include "attendance.h"
#include "camera.h"

/*===========================================================================
 * 静态辅助函数声明
 *===========================================================================*/

/**
 * @brief 从文件加载历史考勤记录
 * @details 解析RECORD_FILE每行数据, 重建内存链表
 */
static int load_records_from_file(void);

/**
 * @brief 将单条记录追加写入文件
 * @param record  要写入的记录指针
 * @return  成功返回0, 失败返回-1
 */
static int append_record_to_file(const attendance_record_t *record);

/**
 * @brief 释放记录链表
 */
static void free_record_list(void);

/**
 * @brief 判断两条时间戳是否属于同一天
 * @param ts1  时间戳1 "YYYY-MM-DD HH:MM:SS"
 * @param ts2  时间戳2 "YYYY-MM-DD HH:MM:SS"
 * @return  1=同一天, 0=不同天
 */
static int is_same_day(const char *ts1, const char *ts2);

/*===========================================================================
 * 考勤模块初始化
 *===========================================================================*/

/**
 * @brief 初始化考勤模块
 *
 * @details 执行以下操作:
 *          1. 确保照片保存目录存在
 *          2. 从磁盘加载历史记录
 *          3. 扫描记录, 判断今日打卡状态
 *
 * @return  成功返回0
 */
int attendance_init(void)
{
    printf("[ATTEND] 考勤模块初始化开始...\n");

    /* 确保照片目录存在 */
    mkdir(PHOTO_DIR, 0755);

    /* 加载历史记录 */
    if (load_records_from_file() < 0) {
        printf("[ATTEND] 未找到历史记录文件, 将创建新文件\n");
    }

    /* 检查今日打卡状态 */
    char today[32];
    get_current_time_str(today, sizeof(today), "%Y-%m-%d %H:%M:%S");

    pthread_mutex_lock(&record_mutex);
    attendance_record_t *cur = g_record_head;
    while (cur) {
        if (is_same_day(cur->timestamp, today)) {
            if (cur->type == CLOCK_IN) {
                g_today_clocked_in = 1;
            } else if (cur->type == CLOCK_OUT) {
                g_today_clocked_out = 1;
            }
        }
        cur = cur->next;
    }
    pthread_mutex_unlock(&record_mutex);

    printf("[ATTEND] 今日状态: 上班=%s, 下班=%s\n",
           g_today_clocked_in  ? "已打卡" : "未打卡",
           g_today_clocked_out ? "已打卡" : "未打卡");
    printf("[ATTEND] 考勤模块初始化完成\n");
    return 0;
}

/*===========================================================================
 * 上班打卡
 *===========================================================================*/

/**
 * @brief 执行上班打卡操作
 *
 * @details 完整打卡流程:
 *          1. 加锁检查今日是否已打卡
 *          2. 获取当前时间戳
 *          3. 触发摄像头拍照 (通过信号量)
 *          4. 等待拍照完成
 *          5. 创建考勤记录节点
 *          6. 插入链表头部
 *          7. 追加写入文件
 *          8. 更新状态标志
 *          9. 解锁
 *
 * @param photo_path_out  输出拍照文件路径 (可为NULL)
 * @param path_size       photo_path_out缓冲区大小
 * @return  0=成功, 1=已打卡(跳过), -1=错误
 */
int attendance_clock_in(char *photo_path_out, size_t path_size)
{
    /* 检查今日是否已打卡 */
    if (g_today_clocked_in) {
        printf("[ATTEND] 今日已上班打卡, 请勿重复操作\n");
        return 1;
    }

    printf("[ATTEND] ====== 上班打卡 ======\n");

    /* ---- 触发摄像头拍照 ---- */
    sem_post(&photo_sem);  /* 通知摄像头线程保存当前帧 */

    /* 等待拍照完成 (最多等待3秒) */
    struct timespec timeout;
    clock_gettime(CLOCK_REALTIME, &timeout);
    timeout.tv_sec += 3;

    int sem_ret = sem_timedwait(&photo_done_sem, &timeout);
    if (sem_ret < 0) {
        fprintf(stderr, "[ATTEND] 等待拍照超时或失败\n");
        return -1;
    }

    /* ---- 构造拍照文件名 ---- */
    char photo_name[256] = {0};
    char time_part[32];
    get_current_time_str(time_part, sizeof(time_part),
                         "%Y-%m-%d_%H-%M-%S");
    snprintf(photo_name, sizeof(photo_name),
             "%sIN_%s.bmp", PHOTO_DIR, time_part);

    /* ---- 创建考勤记录 ---- */
    attendance_record_t *new_record = calloc(1, sizeof(attendance_record_t));
    if (!new_record) {
        perror("[ATTEND] 分配记录内存失败");
        return -1;
    }

    new_record->type = CLOCK_IN;
    get_current_time_str(new_record->timestamp,
                         sizeof(new_record->timestamp),
                         "%Y-%m-%d %H:%M:%S");
    safe_strcpy(new_record->photo_path, photo_name,
                sizeof(new_record->photo_path));

    /* ---- 插入链表头部 ---- */
    pthread_mutex_lock(&record_mutex);
    new_record->next = g_record_head;
    g_record_head    = new_record;
    g_record_count++;
    g_today_clocked_in = 1;
    pthread_mutex_unlock(&record_mutex);

    /* ---- 持久化到文件 ---- */
    append_record_to_file(new_record);

    /* ---- 输出照片路径 ---- */
    if (photo_path_out && path_size > 0) {
        safe_strcpy(photo_path_out, photo_name, path_size);
    }

    printf("[ATTEND] 上班打卡成功! 时间: %s\n", new_record->timestamp);
    printf("[ATTEND] 照片: %s\n", photo_name);
    printf("[ATTEND] 当前总记录数: %d\n", g_record_count);

    return 0;
}

/*===========================================================================
 * 下班打卡
 *===========================================================================*/

/**
 * @brief 执行下班打卡操作
 * @details 流程与attendance_clock_in相同, 区别是:
 *          - 类型为CLOCK_OUT
 *          - 照片文件名前缀为"OUT_"
 * @param photo_path_out  输出拍照文件路径
 * @param path_size       缓冲区大小
 * @return  0=成功, 1=已打卡, -1=错误
 */
int attendance_clock_out(char *photo_path_out, size_t path_size)
{
    /* 检查今日是否已下班打卡 */
    if (g_today_clocked_out) {
        printf("[ATTEND] 今日已下班打卡, 请勿重复操作\n");
        return 1;
    }

    printf("[ATTEND] ====== 下班打卡 ======\n");

    /* ---- 触发摄像头拍照 ---- */
    sem_post(&photo_sem);

    /* 等待拍照完成 (最多等待3秒) */
    struct timespec timeout;
    clock_gettime(CLOCK_REALTIME, &timeout);
    timeout.tv_sec += 3;

    int sem_ret = sem_timedwait(&photo_done_sem, &timeout);
    if (sem_ret < 0) {
        fprintf(stderr, "[ATTEND] 等待拍照超时或失败\n");
        return -1;
    }

    /* ---- 构造文件名 ---- */
    char photo_name[256] = {0};
    char time_part[32];
    get_current_time_str(time_part, sizeof(time_part),
                         "%Y-%m-%d_%H-%M-%S");
    snprintf(photo_name, sizeof(photo_name),
             "%sOUT_%s.bmp", PHOTO_DIR, time_part);

    /* ---- 创建考勤记录 ---- */
    attendance_record_t *new_record = calloc(1, sizeof(attendance_record_t));
    if (!new_record) {
        perror("[ATTEND] 分配记录内存失败");
        return -1;
    }

    new_record->type = CLOCK_OUT;
    get_current_time_str(new_record->timestamp,
                         sizeof(new_record->timestamp),
                         "%Y-%m-%d %H:%M:%S");
    safe_strcpy(new_record->photo_path, photo_name,
                sizeof(new_record->photo_path));

    /* ---- 插入链表头部 ---- */
    pthread_mutex_lock(&record_mutex);
    new_record->next = g_record_head;
    g_record_head    = new_record;
    g_record_count++;
    g_today_clocked_out = 1;
    pthread_mutex_unlock(&record_mutex);

    /* ---- 持久化到文件 ---- */
    append_record_to_file(new_record);

    if (photo_path_out && path_size > 0) {
        safe_strcpy(photo_path_out, photo_name, path_size);
    }

    printf("[ATTEND] 下班打卡成功! 时间: %s\n", new_record->timestamp);
    printf("[ATTEND] 照片: %s\n", photo_name);
    printf("[ATTEND] 当前总记录数: %d\n", g_record_count);

    return 0;
}

/*===========================================================================
 * 统计信息计算
 *===========================================================================*/

/**
 * @brief 计算考勤统计数据
 *
 * @details 遍历所有记录, 统计:
 *          - total_clock_in:  总上班打卡次数
 *          - total_clock_out: 总下班打卡次数
 *          - total_work_days: 有效工作天数 (有上班打卡的天数)
 *          - earliest_in:     最早到岗时间 (HH:MM格式)
 *          - latest_out:      最晚离岗时间 (HH:MM格式)
 *          - avg_in_time:     平均到岗时间
 *          - avg_out_time:    平均离岗时间
 *
 * @param stats  输出结构体指针
 * @return  成功返回0
 */
int attendance_get_stats(attendance_stats_t *stats)
{
    if (!stats) return -1;
    memset(stats, 0, sizeof(attendance_stats_t));

    pthread_mutex_lock(&record_mutex);

    /* 用于计算平均时间的累加值 */
    int in_minutes_sum  = 0;   /* 到岗分钟数累加 */
    int out_minutes_sum = 0;   /* 离岗分钟数累加 */
    int earliest_min    = 24 * 60 + 1;  /* 最早到岗分钟数 */
    int latest_min      = -1;           /* 最晚离岗分钟数 */

    attendance_record_t *cur = g_record_head;
    while (cur) {
        if (cur->type == CLOCK_IN) {
            stats->total_clock_in++;

            /* 解析时间: "YYYY-MM-DD HH:MM:SS" → 提取HH和MM */
            int h = 0, m = 0;
            if (sscanf(cur->timestamp + 11, "%d:%d", &h, &m) == 2) {
                int minutes = h * 60 + m;
                in_minutes_sum += minutes;
                if (minutes < earliest_min) {
                    earliest_min = minutes;
                    snprintf(stats->earliest_in,
                             sizeof(stats->earliest_in),
                             "%02d:%02d", h, m);
                }
            }
        } else if (cur->type == CLOCK_OUT) {
            stats->total_clock_out++;

            int h = 0, m = 0;
            if (sscanf(cur->timestamp + 11, "%d:%d", &h, &m) == 2) {
                int minutes = h * 60 + m;
                out_minutes_sum += minutes;
                if (minutes > latest_min) {
                    latest_min = minutes;
                    snprintf(stats->latest_out,
                             sizeof(stats->latest_out),
                             "%02d:%02d", h, m);
                }
            }
        }
        cur = cur->next;
    }

    /* 计算工作天数 (上班打卡次数即为工作天数) */
    stats->total_work_days = stats->total_clock_in;

    /* 计算平均时间 */
    if (stats->total_clock_in > 0) {
        int avg_min = in_minutes_sum / stats->total_clock_in;
        snprintf(stats->avg_in_time, sizeof(stats->avg_in_time),
                 "%02d:%02d", avg_min / 60, avg_min % 60);
    } else {
        safe_strcpy(stats->avg_in_time, "--:--",
                    sizeof(stats->avg_in_time));
    }

    if (stats->total_clock_out > 0) {
        int avg_min = out_minutes_sum / stats->total_clock_out;
        snprintf(stats->avg_out_time, sizeof(stats->avg_out_time),
                 "%02d:%02d", avg_min / 60, avg_min % 60);
    } else {
        safe_strcpy(stats->avg_out_time, "--:--",
                    sizeof(stats->avg_out_time));
    }

    /* 处理边界情况 */
    if (earliest_min > 24 * 60) {
        safe_strcpy(stats->earliest_in, "--:--",
                    sizeof(stats->earliest_in));
    }
    if (latest_min < 0) {
        safe_strcpy(stats->latest_out, "--:--",
                    sizeof(stats->latest_out));
    }

    pthread_mutex_unlock(&record_mutex);

    printf("[ATTEND] 统计: 上班%d次, 下班%d次, 工作%d天\n",
           stats->total_clock_in, stats->total_clock_out,
           stats->total_work_days);
    printf("[ATTEND] 最早到岗=%s, 最晚离岗=%s\n",
           stats->earliest_in, stats->latest_out);
    printf("[ATTEND] 平均到岗=%s, 平均离岗=%s\n",
           stats->avg_in_time, stats->avg_out_time);

    return 0;
}

/*===========================================================================
 * 记录查询接口
 *===========================================================================*/

/**
 * @brief 获取考勤记录链表头指针
 * @return  链表头指针 (只读)
 */
const attendance_record_t *attendance_get_records(void)
{
    return g_record_head;
}

/**
 * @brief 按索引获取记录
 * @param index  0 = 最新记录, 递增=更早的记录
 * @return  记录指针或NULL
 */
const attendance_record_t *attendance_get_record(int index)
{
    if (index < 0) return NULL;

    pthread_mutex_lock(&record_mutex);

    attendance_record_t *cur = g_record_head;
    int i = 0;
    while (cur && i < index) {
        cur = cur->next;
        i++;
    }

    pthread_mutex_unlock(&record_mutex);
    return cur;
}

/**
 * @brief 检查今日是否已上班打卡
 */
int attendance_is_clocked_in_today(void)
{
    return g_today_clocked_in;
}

/**
 * @brief 检查今日是否已下班打卡
 */
int attendance_is_clocked_out_today(void)
{
    return g_today_clocked_out;
}

/*===========================================================================
 * 资源释放
 *===========================================================================*/

/**
 * @brief 释放考勤模块所有资源
 */
void attendance_release(void)
{
    pthread_mutex_lock(&record_mutex);
    free_record_list();
    g_record_head  = NULL;
    g_record_count = 0;
    pthread_mutex_unlock(&record_mutex);

    printf("[ATTEND] 考勤模块资源已释放\n");
}

/*===========================================================================
 * 静态辅助函数实现
 *===========================================================================*/

/**
 * @brief 从磁盘文件加载考勤记录到内存链表
 *
 * @details 文件格式: "IN|2026-06-26 09:00:00|/path/to/photo.bmp"
 *          每行一条记录, 字段用'|'分隔
 *
 * @return  成功返回0, 文件不存在返回-1
 */
static int load_records_from_file(void)
{
    FILE *fp = fopen(RECORD_FILE, "r");
    if (!fp) {
        printf("[ATTEND] 记录文件 %s 不存在, 将创建新文件\n", RECORD_FILE);
        return -1;
    }

    printf("[ATTEND] 正在加载历史考勤记录...\n");

    char line[512];
    int  loaded = 0;

    while (fgets(line, sizeof(line), fp)) {
        /* 移除末尾换行符 */
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n') {
            line[len - 1] = '\0';
        }
        if (len > 1 && line[len - 2] == '\r') {
            line[len - 2] = '\0';
        }

        /* 解析字段: type|timestamp|photo_path */
        char *type_ptr  = strtok(line, "|");
        char *time_ptr  = strtok(NULL, "|");
        char *photo_ptr = strtok(NULL, "|");

        if (!type_ptr || !time_ptr) {
            continue;  /* 跳过格式错误的行 */
        }

        /* 创建新记录节点 */
        attendance_record_t *rec = calloc(1, sizeof(attendance_record_t));
        if (!rec) {
            perror("[ATTEND] 加载记录时内存分配失败");
            break;
        }

        rec->type = (strcmp(type_ptr, "IN") == 0) ? CLOCK_IN : CLOCK_OUT;
        safe_strcpy(rec->timestamp, time_ptr, sizeof(rec->timestamp));
        if (photo_ptr) {
            safe_strcpy(rec->photo_path, photo_ptr, sizeof(rec->photo_path));
        }

        /* 插入链表头部 */
        rec->next      = g_record_head;
        g_record_head  = rec;
        g_record_count++;
        loaded++;
    }

    fclose(fp);
    printf("[ATTEND] 已加载 %d 条历史记录\n", loaded);
    return 0;
}

/**
 * @brief 将单条记录追加写入磁盘文件
 *
 * @param record  要写入的记录
 * @return  成功返回0
 */
static int append_record_to_file(const attendance_record_t *record)
{
    if (!record) return -1;

    FILE *fp = fopen(RECORD_FILE, "a");  /* 追加模式 */
    if (!fp) {
        perror("[ATTEND] 打开记录文件失败");
        return -1;
    }

    const char *type_str = (record->type == CLOCK_IN) ? "IN" : "OUT";
    fprintf(fp, "%s|%s|%s\n",
            type_str,
            record->timestamp,
            record->photo_path);

    fclose(fp);
    return 0;
}

/**
 * @brief 释放记录链表所有节点内存
 */
static void free_record_list(void)
{
    attendance_record_t *cur  = g_record_head;
    attendance_record_t *next = NULL;

    while (cur) {
        next = cur->next;
        free(cur);
        cur = next;
    }
}

/**
 * @brief 判断两个时间戳是否属于同一天
 * @details 比较前10个字符 "YYYY-MM-DD"
 */
static int is_same_day(const char *ts1, const char *ts2)
{
    if (!ts1 || !ts2) return 0;
    return (strncmp(ts1, ts2, 10) == 0);
}
