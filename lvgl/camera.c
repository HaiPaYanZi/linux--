/**
 * @file    camera.c
 * @brief   摄像头模块实现 - 基于V4L2的嵌入式Linux视频采集
 *
 * @details 本模块实现了以下核心功能:
 *          1. V4L2摄像头设备初始化与配置
 *          2. 视频帧循环采集 (独立线程)
 *          3. YUYV→ARGB8888色彩空间转换
 *          4. 图像缩放 (最近邻插值)
 *          5. 拍照保存为24位BMP文件
 *          6. 资源安全释放
 *
 * 线程安全设计:
 *  - 帧缓冲区(frame_buffer / argb_frame)由frame_mutex保护
 *  - 摄像头线程通过photo_sem信号量接收拍照请求
 *  - 拍照完成后通过photo_done_sem通知调用方
 *  - g_running标志控制线程退出, 由SIGINT/SIGTERM信号设置
 *
 * 依赖硬件:
 *  - GEC6818开发板
 *  - USB摄像头 (V4L2兼容, 支持YUYV格式, /dev/video7)
 *
 * @author  考勤系统项目组
 * @date    2026
 */

#include "camera.h"

/*===========================================================================
 * 静态全局变量 (摄像头模块私有)
 *===========================================================================*/

/** @brief 摄像头设备文件描述符 */
static int camera_fd = -1;

/** @brief V4L2缓冲区数组 */
static camera_buffer_t *buffers = NULL;

/** @brief 缓冲区数量 */
static unsigned int n_buffers = 0;

/** @brief 当前视频格式 */
static unsigned int current_pixel_format = V4L2_PIX_FMT_YUYV;

/*===========================================================================
 * YUYV → ARGB8888 色彩空间转换
 *===========================================================================*/

/**
 * @brief 将YUYV(YUY2)格式数据转换为32位ARGB格式
 *
 * @details YUYV数据排列方式 (每4字节一组):
 *          [Y0][U][Y1][V] → 两个像素共用UV分量
 *
 *          YUV→RGB转换公式 (ITU-R BT.601 标准):
 *          R = Y + 1.402 * (V - 128)
 *          G = Y - 0.344 * (U - 128) - 0.714 * (V - 128)
 *          B = Y + 1.772 * (U - 128)
 *
 *          为避免浮点运算, 使用整数近似:
 *          R = Y + (1402 * (V-128)) / 1000
 *          G = Y - (344 * (U-128) + 714 * (V-128)) / 1000
 *          B = Y + (1772 * (U-128)) / 1000
 *
 * @param yuyv   输入YUYV原始数据指针
 * @param argb   输出ARGB8888数据指针 (调用者分配空间)
 * @param width  图像宽度(像素)
 * @param height 图像高度(像素)
 */
void yuyv_to_argb(const unsigned char *yuyv, unsigned int *argb,
                  int width, int height)
{
    int y1, y2, u, v;          /* YUV分量值 */
    int r, g, b;               /* RGB分量值 */
    int pos = 0;               /* ARGB输出索引 */
    int base_idx;              /* YUYV源数据索引 */

    for (int i = 0; i < height; i++) {
        for (int j = 0; j < width; j += 2) {
            /* YUYV每个像素占2字节, 每次处理2个像素(4字节) */
            base_idx = i * width * 2 + j * 2;

            y1 = yuyv[base_idx];          /* Y0: 第一个像素亮度 */
            u  = yuyv[base_idx + 1];       /* U:  蓝色色度(共用) */
            y2 = yuyv[base_idx + 2];       /* Y1: 第二个像素亮度 */
            v  = yuyv[base_idx + 3];       /* V:  红色色度(共用) */

            /* ---- 转换第一个像素 ---- */
            r = y1 + (1402 * (v - 128)) / 1000;
            g = y1 - (344 * (u - 128)) / 1000 - (714 * (v - 128)) / 1000;
            b = y1 + (1772 * (u - 128)) / 1000;

            /* 边界钳位 [0, 255] */
            r = (r < 0) ? 0 : ((r > 255) ? 255 : r);
            g = (g < 0) ? 0 : ((g > 255) ? 255 : g);
            b = (b < 0) ? 0 : ((b > 255) ? 255 : b);

            /* ARGB8888格式: [A][R][G][B], Alpha固定为255(不透明) */
            argb[pos++] = (255 << 24) | (r << 16) | (g << 8) | b;

            /* ---- 转换第二个像素 ---- */
            r = y2 + (1402 * (v - 128)) / 1000;
            g = y2 - (344 * (u - 128)) / 1000 - (714 * (v - 128)) / 1000;
            b = y2 + (1772 * (u - 128)) / 1000;

            r = (r < 0) ? 0 : ((r > 255) ? 255 : r);
            g = (g < 0) ? 0 : ((g > 255) ? 255 : g);
            b = (b < 0) ? 0 : ((b > 255) ? 255 : b);

            argb[pos++] = (255 << 24) | (r << 16) | (g << 8) | b;
        }
    }
}

/*===========================================================================
 * 图像缩放 (最近邻插值)
 *===========================================================================*/

/**
 * @brief 使用最近邻插值将ARGB图像缩放至目标分辨率
 *
 * @param src    源ARGB图像数据
 * @param dst    目标ARGB图像数据 (调用者分配: dst_w * dst_h * 4 字节)
 * @param src_w  源图像宽度
 * @param src_h  源图像高度
 * @param dst_w  目标图像宽度
 * @param dst_h  目标图像高度
 */
void scale_argb_image(const unsigned int *src, unsigned int *dst,
                      int src_w, int src_h, int dst_w, int dst_h)
{
    if (!src || !dst) return;

    for (int y = 0; y < dst_h; y++) {
        for (int x = 0; x < dst_w; x++) {
            /* 最近邻插值: 按比例计算源像素坐标 */
            int src_x = x * src_w / dst_w;
            int src_y = y * src_h / dst_h;
            dst[y * dst_w + x] = src[src_y * src_w + src_x];
        }
    }
}

/*===========================================================================
 * 摄像头设备初始化
 *===========================================================================*/

/**
 * @brief 初始化V4L2摄像头设备
 *
 * @details 完整初始化流程:
 *          1. 打开设备节点 (非阻塞模式)
 *          2. VIDIOC_QUERYCAP: 查询设备能力
 *          3. VIDIOC_S_FMT:   设置视频格式(YUYV 640x480)
 *          4. VIDIOC_REQBUFS: 申请4个内存映射缓冲区
 *          5. mmap():         映射每个缓冲区到用户空间
 *          6. VIDIOC_QBUF:    将所有缓冲区入队
 *          7. VIDIOC_STREAMON:启动视频流
 *
 * @return  成功返回0, 失败返回-1
 */
int camera_init(void)
{
    struct v4l2_capability    cap;   /* 设备能力 */
    struct v4l2_format        fmt;   /* 视频格式 */
    struct v4l2_requestbuffers req;  /* 缓冲区请求 */
    enum v4l2_buf_type        type;  /* 缓冲区类型 */

    /* ---- 1. 打开摄像头设备 ---- */
    /* O_RDWR: 读写模式 | O_NONBLOCK: 非阻塞(配合select使用) */
    camera_fd = open(CAMERA_DEV, O_RDWR | O_NONBLOCK, 0);
    if (camera_fd == -1) {
        perror("[CAMERA] 打开摄像头设备失败");
        return -1;
    }
    printf("[CAMERA] 设备 %s 打开成功\n", CAMERA_DEV);

    /* ---- 2. 查询设备能力 ---- */
    if (ioctl(camera_fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("[CAMERA] 查询设备能力失败");
        close(camera_fd);
        camera_fd = -1;
        return -1;
    }
    printf("[CAMERA] 设备名称: %s\n", cap.card);
    printf("[CAMERA] 驱动名称: %s\n", cap.driver);

    /* 验证是否支持视频捕获 */
    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE)) {
        fprintf(stderr, "[CAMERA] 设备不支持视频捕获\n");
        close(camera_fd);
        camera_fd = -1;
        return -1;
    }

    /* 验证是否支持流式传输 */
    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "[CAMERA] 设备不支持流传输\n");
        close(camera_fd);
        camera_fd = -1;
        return -1;
    }

    /* ---- 3. 设置视频格式 ---- */
    memset(&fmt, 0, sizeof(fmt));
    fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width       = CAM_WIDTH;
    fmt.fmt.pix.height      = CAM_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;  /* YUYV 4:2:2 */
    fmt.fmt.pix.field       = V4L2_FIELD_NONE;    /* 逐行扫描 */

    if (ioctl(camera_fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("[CAMERA] 设置YUYV格式失败");
        close(camera_fd);
        camera_fd = -1;
        return -1;
    }

    /* 记录实际使用的像素格式 */
    current_pixel_format = fmt.fmt.pix.pixelformat;
    printf("[CAMERA] 视频格式: %dx%d, FourCC=%.4s\n",
           fmt.fmt.pix.width, fmt.fmt.pix.height,
           (char*)&fmt.fmt.pix.pixelformat);

    /* ---- 4. 申请视频缓冲区 ---- */
    memset(&req, 0, sizeof(req));
    req.count  = BUFFER_COUNT;
    req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;  /* 内存映射方式 */

    if (ioctl(camera_fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("[CAMERA] 申请视频缓冲区失败");
        close(camera_fd);
        camera_fd = -1;
        return -1;
    }

    if (req.count < BUFFER_COUNT) {
        fprintf(stderr, "[CAMERA] 缓冲区数量不足 (需要%d, 实际%d)\n",
                BUFFER_COUNT, req.count);
        close(camera_fd);
        camera_fd = -1;
        return -1;
    }

    /* ---- 5. 分配并映射缓冲区 ---- */
    buffers = calloc(req.count, sizeof(camera_buffer_t));
    if (!buffers) {
        perror("[CAMERA] 分配缓冲区结构体内存失败");
        close(camera_fd);
        camera_fd = -1;
        return -1;
    }
    n_buffers = req.count;

    for (unsigned int i = 0; i < n_buffers; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index  = i;

        /* 查询缓冲区信息 */
        if (ioctl(camera_fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("[CAMERA] 查询缓冲区信息失败");
            camera_release();
            return -1;
        }

        buffers[i].length = buf.length;

        /* 内存映射: 内核空间→用户空间 */
        buffers[i].start = mmap(NULL,               /* 内核选择地址 */
                                buf.length,          /* 映射长度 */
                                PROT_READ | PROT_WRITE, /* 可读写 */
                                MAP_SHARED,          /* 共享映射 */
                                camera_fd,
                                buf.m.offset);       /* 偏移量 */

        if (buffers[i].start == MAP_FAILED) {
            perror("[CAMERA] mmap内存映射失败");
            camera_release();
            return -1;
        }

        printf("[CAMERA] 缓冲区[%d]: 地址=%p, 长度=%u\n",
               i, buffers[i].start, (unsigned int)buffers[i].length);
    }

    /* ---- 6. 将所有缓冲区入队 ---- */
    for (unsigned int i = 0; i < n_buffers; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index  = i;

        if (ioctl(camera_fd, VIDIOC_QBUF, &buf) < 0) {
            perror("[CAMERA] 缓冲区入队失败");
            camera_release();
            return -1;
        }
    }

    /* ---- 7. 启动视频流 ---- */
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(camera_fd, VIDIOC_STREAMON, &type) < 0) {
        perror("[CAMERA] 启动视频流失败");
        camera_release();
        return -1;
    }

    printf("[CAMERA] 摄像头初始化完成, 视频流已启动\n");
    return 0;
}

/*===========================================================================
 * 摄像头采集线程
 *===========================================================================*/

/**
 * @brief 摄像头视频采集线程主函数
 *
 * @details 线程工作循环:
 *          ┌──────────────────────────────────┐
 *          │ 1. select() 等待帧数据就绪(2s超时) │
 *          │ 2. VIDIOC_DQBUF 取出帧             │
 *          │ 3. lock(frame_mutex)              │
 *          │ 4. 复制帧到全局缓冲区              │
 *          │ 5. YUYV→ARGB转换                  │
 *          │ 6. 更新时间戳                      │
 *          │ 7. unlock(frame_mutex)            │
 *          │ 8. 检查photo_sem (拍照请求)       │
 *          │    有请求→保存BMP→post(photo_done) │
 *          │ 9. VIDIOC_QBUF 放回缓冲区          │
 *          │10. 检查g_running, 为0则退出        │
 *          └──────────────────────────────────┘
 *
 * @param arg  未使用, 传NULL
 * @return     线程退出返回NULL
 */
void *camera_capture_thread(void *arg)
{
    struct v4l2_buffer buf;
    fd_set             fds;       /* select文件描述符集合 */
    struct timeval     tv;        /* select超时时间 */
    int                ret;       /* 各函数返回值 */

    printf("[CAMERA] 采集线程启动 (TID=%lu)\n",
           (unsigned long)pthread_self());

    while (g_running) {
        /* ---- 步骤1: select等待帧数据 ---- */
        FD_ZERO(&fds);
        FD_SET(camera_fd, &fds);

        tv.tv_sec  = 2;    /* 超时2秒 (检测g_running变化) */
        tv.tv_usec = 0;

        ret = select(camera_fd + 1, &fds, NULL, NULL, &tv);

        if (ret == -1) {
            /* EINTR: 被信号中断, 继续循环检查g_running */
            if (errno == EINTR) continue;
            perror("[CAMERA] select错误");
            break;
        }

        if (ret == 0) {
            /* 超时, 继续循环 (检查g_running) */
            continue;
        }

        /* ---- 步骤2: 取出帧缓冲区 ---- */
        memset(&buf, 0, sizeof(buf));
        buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(camera_fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EINTR) continue;
            perror("[CAMERA] DQBUF取出缓冲区失败");
            break;
        }

        /* ---- 步骤3-6: 加锁→复制→转换→更新时间戳→解锁 ---- */
        pthread_mutex_lock(&frame_mutex);

        /* 复制原始YUYV数据到全局缓冲区 */
        size_t copy_size = (buf.bytesused < g_frame_size)
                           ? buf.bytesused : g_frame_size;
        memcpy(g_frame_buffer, buffers[buf.index].start, copy_size);

        /* YUYV→ARGB8888转换 (用于LCD显示与照片保存) */
        yuyv_to_argb(g_frame_buffer, g_argb_frame, CAM_WIDTH, CAM_HEIGHT);

        /* 更新当前时间戳 */
        get_current_time_str(g_current_time_str,
                             sizeof(g_current_time_str),
                             "%Y-%m-%d %H:%M:%S");

        pthread_mutex_unlock(&frame_mutex);

        /* ---- 步骤8: 检查拍照请求 ---- */
        /* sem_trywait非阻塞检测, 若有拍照请求则返回0 */
        if (sem_trywait(&photo_sem) == 0) {
            /* 拍照: 保存当前帧为BMP文件 */
            char photo_name[256] = {0};
            int save_ret = camera_save_photo(photo_name, sizeof(photo_name));
            if (save_ret == 0) {
                printf("[CAMERA] 拍照成功: %s\n", photo_name);
            } else {
                fprintf(stderr, "[CAMERA] 拍照失败\n");
            }
            /* 通知主线程拍照完成 */
            sem_post(&photo_done_sem);
        }

        /* ---- 步骤9: 缓冲区重新入队 ---- */
        if (ioctl(camera_fd, VIDIOC_QBUF, &buf) < 0) {
            perror("[CAMERA] QBUF缓冲区入队失败");
            break;
        }
    }

    printf("[CAMERA] 采集线程退出\n");
    return NULL;
}

/*===========================================================================
 * 拍照保存为BMP文件
 *===========================================================================*/

/**
 * @brief 将当前ARGB帧保存为24位BMP文件
 *
 * @details BMP文件格式 (Windows BITMAPFILEHEADER + BITMAPINFOHEADER):
 *          - 文件头: 14字节 (签名"BM", 文件大小, 保留, 数据偏移)
 *          - 信息头: 40字节 (宽, 高, 色深, 压缩方式等)
 *          - 像素数据: BGR顺序, 每行4字节对齐, 自底向上存储
 *
 * @param filename  输出: 生成的完整文件路径
 * @param size      filename缓冲区大小
 * @return          成功返回0, 失败返回-1
 */
int camera_save_photo(char *filename, size_t size)
{
    /* 参数检查 */
    if (!g_argb_frame) {
        fprintf(stderr, "[CAMERA] ARGB帧缓冲区未初始化\n");
        return -1;
    }

    /* ---- 构造文件名 ---- */
    if (filename && size > 0) {
        /* 以当前时间戳命名: /root/attendance_photos/2026-06-26_09-30-00.bmp */
        char time_part[32];
        get_current_time_str(time_part, sizeof(time_part),
                             "%Y-%m-%d_%H-%M-%S");
        snprintf(filename, size, "%s%s.bmp", PHOTO_DIR, time_part);
    }

    /* ---- 确保照片目录存在 ---- */
    /* 简单尝试创建目录, 若已存在则忽略错误 */
    mkdir(PHOTO_DIR, 0755);

    /* ---- 打开文件 ---- */
    const char *save_path = filename ? filename : "/tmp/attendance_photo.bmp";
    FILE *fp = fopen(save_path, "wb");
    if (!fp) {
        perror("[CAMERA] 创建BMP文件失败");
        return -1;
    }

    /* ---- 计算BMP参数 ---- */
    int width  = CAM_WIDTH;
    int height = CAM_HEIGHT;
    /* BMP每行必须4字节对齐 */
    int row_size = (width * 3 + 3) & ~3;   /* 向上取整到4的倍数 */
    int data_size = row_size * height;
    int file_size = 54 + data_size;        /* 54 = 14(文件头) + 40(信息头) */

    /* ---- 写入BMP文件头 (14字节) ---- */
    unsigned char bmp_header[14] = {0};
    bmp_header[0]  = 'B';               /* 签名 "BM" */
    bmp_header[1]  = 'M';
    bmp_header[2]  = (file_size >> 0)  & 0xFF;   /* 文件大小 (小端) */
    bmp_header[3]  = (file_size >> 8)  & 0xFF;
    bmp_header[4]  = (file_size >> 16) & 0xFF;
    bmp_header[5]  = (file_size >> 24) & 0xFF;
    bmp_header[10] = 54;                /* 像素数据偏移 = 54字节 */
    fwrite(bmp_header, 1, 14, fp);

    /* ---- 写入BMP信息头 (40字节) ---- */
    unsigned char info_header[40] = {0};
    info_header[0]  = 40;               /* 信息头大小 */
    info_header[4]  = (width >> 0)  & 0xFF;      /* 宽度 (小端) */
    info_header[5]  = (width >> 8)  & 0xFF;
    info_header[6]  = (width >> 16) & 0xFF;
    info_header[7]  = (width >> 24) & 0xFF;
    info_header[8]  = (height >> 0)  & 0xFF;     /* 高度 (小端) */
    info_header[9]  = (height >> 8)  & 0xFF;
    info_header[10] = (height >> 16) & 0xFF;
    info_header[11] = (height >> 24) & 0xFF;
    info_header[12] = 1;                /* 色彩平面数 = 1 */
    info_header[14] = 24;               /* 每像素位数 = 24 (RGB) */
    fwrite(info_header, 1, 40, fp);

    /* ---- 写入像素数据 (BGR顺序, 自底向上) ---- */
    /* 分配行缓冲区 (已对齐) */
    unsigned char *row_buf = calloc(1, row_size);
    if (!row_buf) {
        perror("[CAMERA] 分配BMP行缓冲区失败");
        fclose(fp);
        return -1;
    }

    /* BMP存储顺序: 最后一行在最前面 (bottom-up) */
    for (int y = height - 1; y >= 0; y--) {
        for (int x = 0; x < width; x++) {
            unsigned int pixel = g_argb_frame[y * width + x];
            /* ARGB→BGR: 提取RGB分量, 丢弃Alpha */
            row_buf[x * 3 + 0] = (pixel >> 0)  & 0xFF;   /* B */
            row_buf[x * 3 + 1] = (pixel >> 8)  & 0xFF;   /* G */
            row_buf[x * 3 + 2] = (pixel >> 16) & 0xFF;   /* R */
        }
        fwrite(row_buf, 1, row_size, fp);
    }

    free(row_buf);
    fclose(fp);
    printf("[CAMERA] BMP照片已保存: %s (%dx%d, %d字节)\n",
           save_path, width, height, file_size);
    return 0;
}

/*===========================================================================
 * 资源释放
 *===========================================================================*/

/**
 * @brief 释放摄像头所有资源
 * @details 释放顺序:
 *          1. VIDIOC_STREAMOFF: 停止视频流
 *          2. munmap():        解除所有缓冲区映射
 *          3. free():          释放缓冲区结构体
 *          4. close():         关闭设备文件描述符
 */
void camera_release(void)
{
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    if (camera_fd >= 0) {
        /* 停止视频流 */
        if (ioctl(camera_fd, VIDIOC_STREAMOFF, &type) < 0) {
            perror("[CAMERA] 停止视频流失败");
        }

        /* 解除缓冲区映射 */
        if (buffers) {
            for (unsigned int i = 0; i < n_buffers; i++) {
                if (buffers[i].start && buffers[i].start != MAP_FAILED) {
                    munmap(buffers[i].start, buffers[i].length);
                }
            }
            free(buffers);
            buffers   = NULL;
            n_buffers = 0;
        }

        /* 关闭设备 */
        close(camera_fd);
        camera_fd = -1;
        printf("[CAMERA] 摄像头资源已释放\n");
    }
}
