/**
 * @file    camera.h
 * @brief   摄像头模块 - V4L2视频采集接口
 * @note    提供摄像头初始化、帧采集、YUYV→ARGB转换、
 *          拍照保存、资源释放等功能。
 *          所有访问帧缓冲区的操作都由frame_mutex保护。
 */

#ifndef __CAMERA_H__
#define __CAMERA_H__

#include "common.h"

/*===========================================================================
 * 摄像头模块API函数声明
 *===========================================================================*/

/**
 * @brief 初始化摄像头设备
 * @details 打开V4L2设备节点，查询设备能力，设置YUYV视频格式，
 *          申请内存映射缓冲区，启动视频流。
 * @return  成功返回0，失败返回-1
 */
int camera_init(void);

/**
 * @brief 摄像头采集线程入口函数
 * @details 循环执行:
 *          1. select()等待帧就绪
 *          2. VIDIOC_DQBUF取出帧
 *          3. 加锁→复制帧数据→YUYV→ARGB转换→解锁
 *          4. 检查拍照信号量，若触发则保存照片
 *          5. VIDIOC_QBUF放回缓冲区
 * @param arg  线程参数(未使用，传NULL)
 * @return     线程退出返回NULL
 */
void *camera_capture_thread(void *arg);

/**
 * @brief 拍照保存当前帧为BMP文件
 * @details 将当前ARGB帧数据保存为24位BMP格式图片。
 *          文件名自动生成为: PHOTO_DIR/YYYY-MM-DD_HH-MM-SS.bmp
 * @param filename  输出文件名缓冲区(若为NULL则自动生成)
 * @param size      文件名缓冲区大小
 * @return  成功返回0，失败返回-1
 */
int camera_save_photo(char *filename, size_t size);

/**
 * @brief 释放摄像头资源
 * @details 停止视频流、解除内存映射、关闭设备。
 */
void camera_release(void);

/**
 * @brief YUYV格式转换为ARGB8888格式
 * @details YUYV每4字节代表2个像素: [Y0][U][Y1][V]
 *          Y分量使用ITU-R BT.601标准转换为RGB
 * @param yuyv   输入的YUYV原始数据
 * @param argb   输出的ARGB8888数据
 * @param width  图像宽度
 * @param height 图像高度
 */
void yuyv_to_argb(const unsigned char *yuyv, unsigned int *argb,
                  int width, int height);

/**
 * @brief 将摄像头分辨率图像缩放至目标分辨率
 * @details 使用最近邻插值进行缩放
 * @param src       源ARGB数据
 * @param dst       目标ARGB数据
 * @param src_w     源宽度
 * @param src_h     源高度
 * @param dst_w     目标宽度
 * @param dst_h     目标高度
 */
void scale_argb_image(const unsigned int *src, unsigned int *dst,
                      int src_w, int src_h, int dst_w, int dst_h);

#endif /* __CAMERA_H__ */
