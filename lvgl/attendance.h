/**
 * @file    attendance.h
 * @brief   考勤管理模块 - 打卡记录管理与统计
 * @note    提供上班/下班打卡、记录查询、统计计算、
 *          文件持久化等功能。
 *          所有访问记录链表的操作都由record_mutex保护。
 */

#ifndef __ATTENDANCE_H__
#define __ATTENDANCE_H__

#include "common.h"

/*===========================================================================
 * 考勤模块API函数声明
 *===========================================================================*/

/**
 * @brief 初始化考勤模块
 * @details 从磁盘文件加载历史考勤记录到内存链表，
 *          解析日期信息判断今日是否已打卡。
 * @return  成功返回0，失败返回-1
 */
int attendance_init(void);

/**
 * @brief 执行上班打卡
 * @details 流程:
 *          1. 检查今日是否已上班打卡
 *          2. 获取当前时间戳
 *          3. 触发摄像头拍照
 *          4. 创建新记录插入链表头部
 *          5. 追加写入磁盘文件
 *          6. 更新统计信息
 * @param photo_path_out  输出: 打卡照片路径(可为NULL)
 * @param path_size       photo_path_out缓冲区大小
 * @return  成功返回0, 已打卡返回1, 错误返回-1
 */
int attendance_clock_in(char *photo_path_out, size_t path_size);

/**
 * @brief 执行下班打卡
 * @details 与上班打卡流程相同, 但记录类型为CLOCK_OUT
 * @param photo_path_out  输出: 打卡照片路径(可为NULL)
 * @param path_size       photo_path_out缓冲区大小
 * @return  成功返回0, 已打卡返回1, 错误返回-1
 */
int attendance_clock_out(char *photo_path_out, size_t path_size);

/**
 * @brief 获取考勤统计信息
 * @details 遍历记录链表, 计算:
 *          - 总上班/下班打卡次数
 *          - 有效工作天数
 *          - 最早到岗/最晚离岗时间
 *          - 平均到岗/离岗时间
 * @param stats  输出: 统计结果结构体
 * @return  成功返回0, 失败返回-1
 */
int attendance_get_stats(attendance_stats_t *stats);

/**
 * @brief 获取所有考勤记录 (返回链表头)
 * @details 调用者通过返回的指针遍历链表。
 *          访问期间不要释放记录, 且需在record_mutex保护下。
 * @return  记录链表头指针 (只读)
 */
const attendance_record_t *attendance_get_records(void);

/**
 * @brief 获取指定索引的考勤记录
 * @param index  记录索引 (0 = 最新记录)
 * @return  记录指针, 索引越界返回NULL
 */
const attendance_record_t *attendance_get_record(int index);

/**
 * @brief 检查今日是否已完成上班打卡
 * @return  1=已打卡, 0=未打卡
 */
int attendance_is_clocked_in_today(void);

/**
 * @brief 检查今日是否已完成下班打卡
 * @return  1=已打卡, 0=未打卡
 */
int attendance_is_clocked_out_today(void);

/**
 * @brief 释放考勤模块资源
 * @details 释放记录链表所有节点的内存
 */
void attendance_release(void);

#endif /* __ATTENDANCE_H__ */
