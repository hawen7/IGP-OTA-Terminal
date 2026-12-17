/**
  * @file    app_ota.c
  * @brief   OTA：App 内固件接收（流式版）——边收边写 W25Q128，不占大块 RAM
  *
  *  三条通道，最后全部汇入同一个流式引擎：
  *    阶段3（串口）: USART1 发 "OTA" -> 回 READY -> 发文本行 "SIZE:<字节数>"
  *                    -> 回 ERASED/SEND NOW -> "发送文件"发 ota_package.bin
  *    阶段4（WiFi） : "GETFW" -> 局域网 HTTP 下载
  *    阶段5（OneNET): "CLOUD" / GUI按钮 / MQTT 周期自动 -> 云端 OTA
  *
  *  升级包格式（make_ota_pkg.py 生成 ota_package.bin）:
  *    [0..3]  固件大小 (uint32 小端)
  *    [4..7]  固件 CRC32 (标准 zip 算法, 与 Bootloader 一致)
  *    [8..]   app.bin 原始数据
  *
  *  流式原理（为什么不再需要 32KB RAM 缓冲）:
  *    LVGL 固件约 280KB，以前"先收进 RAM 再写 Flash"的方案上限 32KB，直接装不下。
  *    现在下载开始前先用 64KB 块擦把 W25Q128 前 1MB 清空（约 2~3 秒，此时链路上
  *    还没有数据流，不存在丢包），然后 +IPD 数据一到达就边解析边按页写入 W25Q128，
  *    同时增量计算 CRC32。写 W25Q 速度约 85KB/s，ESP8266 串口转发上限 11.5KB/s，
  *    富余 7 倍，不会写不过来。收齐后 CRC 比对 -> 写 12 字节升级标志 -> 自动复位。
  *    最终 CRC 以 Bootloader 搬运前那次校验为准（不通过就保留旧 App，不会变砖）。
  *
  *  串口通道必须先发 SIZE 行的原因：
  *    擦除要 2~3 秒，擦除期间 115200 会涌进 30KB+ 数据，没有握手就会丢字节。
  *    先声明大小 -> 擦完再放数据流，顺序就安全了。HTTP 通道没有这个问题，
  *    因为 GET 请求是我们自己发出去的，擦完才开始请求。
  *
  *  W25Q128 布局（与 Bootloader 保持一致）:
  *    扇区 0      0x000000  标志: [0..3]="OTA1" [4..7]=size [8..11]=crc32
  *    扇区 1 起   0x001000  固件数据
  */
#include "app_ota.h"
#include "app_config.h"
#include "bsp_spi_flash.h"
#include "bsp_esp8266.h"
#include "bsp_uart_debug.h"     /* app_printf 声明（#define printf app_printf 要用） */
#include "cmsis_os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 多任务环境：printf 走整句加锁版本，防止输出穿插 */
#define printf app_printf

/* ---------- GUI 数据接口（guiTask 只读，otaTask 写，原子小变量无需加锁） ---------- */
volatile uint8_t g_ota_stage   = 0;   /* 0=空闲 1=检查任务 2=下载中 3=下载完成 */
volatile uint8_t g_ota_percent = 0;   /* 下载进度 0~100 */
volatile uint8_t ota_manual_req = 0;  /* GUI"检查更新"按钮 -> MQTT 循环提前触发检查 */

/* ---------- 与 Bootloader 一致的常量 ---------- */
#define OTA_MAGIC       0x3141544FUL    /* "OTA1" */
#define OTA_FLAG_ADDR   0x00000000UL
#define OTA_FW_ADDR     0x001000UL

/* App 区上限（Bootloader 分区 sector2~10 = 864KB） */
#define OTA_APP_MAX     (864UL * 1024UL)

/* ---------- 流式引擎 ----------
 * 负责把升级包字节流按顺序写进 W25Q128 并增量算 CRC。
 * 包内前 8 字节是 [size][crc]，由引擎自己识别，调用者只管喂数据。 */
#define OTA_WBUF_SIZE   4096UL          /* 一次落盘 4KB（16 页） */

typedef struct {
    uint8_t  active;                    /* 1=正在接收 */
    uint8_t  bad;                       /* 1=包头非法（后面数据全丢弃） */
    uint8_t  done;                      /* 1=固件收齐 */
    uint32_t size;                      /* 固件大小（包头解析出来） */
    uint32_t crc_want;                  /* 包头里的期望 CRC */
    uint32_t crc_calc;                  /* 增量 CRC 内部态 */
    uint32_t got;                       /* 已入库固件字节数 */
    uint8_t  hdr[8];
    uint32_t hdr_cnt;
    uint8_t  wbuf[OTA_WBUF_SIZE];
    uint32_t wbuf_cnt;
} ota_stream_t;

static ota_stream_t s_stream;

static void ota_stream_reset(void)
{
    memset(&s_stream, 0, sizeof(s_stream));
    s_stream.crc_calc = 0xFFFFFFFFUL;
}

/* 增量 CRC（标准 zip 算法，内部态不取反，finish 时再 ^0xFFFFFFFF） */
static uint32_t ota_crc_step(uint32_t crc, uint8_t d)
{
    crc ^= d;
    for (int b = 0; b < 8; b++)
        crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
    return crc;
}

/* wbuf 落盘 */
static void ota_stream_flush(void)
{
    if (s_stream.wbuf_cnt == 0) return;
    W25Q128_BufferWrite(OTA_FW_ADDR + s_stream.got,
                        s_stream.wbuf, (uint16_t)s_stream.wbuf_cnt);
    s_stream.got    += s_stream.wbuf_cnt;
    s_stream.wbuf_cnt = 0;
}

/* 喂固件正文数据（跳过 8 字节包头的部分） */
static void ota_stream_body(const uint8_t *d, uint32_t n)
{
    uint32_t left = n;
    if (s_stream.bad || s_stream.done) return;

    while (left > 0)
    {
        uint32_t room = OTA_WBUF_SIZE - s_stream.wbuf_cnt;
        uint32_t take = (left < room) ? left : room;

        memcpy(&s_stream.wbuf[s_stream.wbuf_cnt], d, take);
        for (uint32_t i = 0; i < take; i++)
            s_stream.crc_calc = ota_crc_step(s_stream.crc_calc, d[i]);
        s_stream.wbuf_cnt += take;
        d    += take;
        left -= take;

        if (s_stream.wbuf_cnt >= OTA_WBUF_SIZE || s_stream.got + s_stream.wbuf_cnt >= s_stream.size)
        {
            ota_stream_flush();
            /* GUI 进度（真实入库量） */
            g_ota_percent = (uint8_t)(s_stream.got * 100UL / s_stream.size);
        }
        if (s_stream.got >= s_stream.size) { s_stream.done = 1; return; }
    }
}

/* 喂原始字节流（含包头），数据源：串口环形缓冲 / +IPD 解析输出 */
static void ota_stream_feed(const uint8_t *d, uint32_t n)
{
    if (s_stream.bad || s_stream.done || !s_stream.active) return;

    while (n > 0)
    {
        if (s_stream.hdr_cnt < 8)
        {
            uint32_t take = 8 - s_stream.hdr_cnt;
            if (take > n) take = n;
            memcpy(&s_stream.hdr[s_stream.hdr_cnt], d, take);
            s_stream.hdr_cnt += take;
            d += take; n -= take;

            if (s_stream.hdr_cnt >= 8)
            {
                memcpy(&s_stream.size,     s_stream.hdr + 0, 4);
                memcpy(&s_stream.crc_want, s_stream.hdr + 4, 4);
                if (s_stream.size == 0 || (s_stream.size & 3UL) || s_stream.size > OTA_APP_MAX)
                {
                    printf("[OTA] bad package header (size=%lu), abort\r\n",
                           (unsigned long)s_stream.size);
                    s_stream.bad = 1;
                    return;
                }
                printf("[OTA] pkg header ok: size=%lu crc=0x%08lX, streaming to W25Q...\r\n",
                       (unsigned long)s_stream.size, (unsigned long)s_stream.crc_want);
                s_stream.active = 2;        /* 2=头已解析，开始收正文 */
            }
        }
        else
        {
            uint32_t remain = s_stream.size - s_stream.got - s_stream.wbuf_cnt;
            uint32_t take = (n < remain) ? n : remain;
            ota_stream_body(d, take);
            d += take; n -= take;
            if (n > 0 && s_stream.done) return;     /* 多余字节（尾随\r\n等）丢弃 */
        }
    }
}

/* 收齐后：CRC 比对 -> 写升级标志。返回 1=成功（随后自动复位/等 'R'） */
static uint8_t ota_stream_finish(void)
{
    uint32_t crc;

    if (s_stream.bad)  { ota_stream_reset(); return 0; }
    if (!s_stream.done)
    {
        printf("[OTA] incomplete (%lu/%lu bytes)\r\n",
               (unsigned long)(s_stream.got + s_stream.wbuf_cnt),
               (unsigned long)s_stream.size);
        ota_stream_reset();
        return 0;
    }

    crc = s_stream.crc_calc ^ 0xFFFFFFFFUL;
    if (crc != s_stream.crc_want)
    {
        printf("[OTA] CRC FAIL (calc=0x%08lX want=0x%08lX)\r\n",
               (unsigned long)crc, (unsigned long)s_stream.crc_want);
        ota_stream_reset();
        return 0;
    }

    printf("[OTA] CRC OK (%lu bytes verified)\r\n", (unsigned long)s_stream.size);
    W25Q128_EraseSector(OTA_FLAG_ADDR);
    {
        uint8_t flag[12];
        uint32_t magic = OTA_MAGIC;
        memcpy(flag + 0, &magic, 4);
        memcpy(flag + 4, &s_stream.size, 4);
        memcpy(flag + 8, &s_stream.crc_want, 4);
        W25Q128_BufferWrite(OTA_FLAG_ADDR, flag, 12);
    }

#if OTA_AUTO_REBOOT
    printf("[OTA] DONE. flag set. Auto reboot in 2s ...\r\n");
#else
    printf("[OTA] DONE. flag set. Send 'R' to reboot and upgrade.\r\n");
#endif
    g_ota_stage = 3;
    ota_stream_reset();
    return 1;
}

/* 下载开始前把 W25Q128 前 1MB 全部擦掉（64KB 块擦 x16，约 2~3 秒）。
 * 标志区一起被清掉，收齐后重写；此刻链路上还没有数据，不存在丢包 */
static void ota_erase_fw_area(void)
{
    uint32_t t0 = HAL_GetTick();
    uint32_t id = W25Q128_ReadJedecID();
    printf("[OTA] JEDEC = 0x%06lX %s\r\n", (unsigned long)id,
           (id == 0xEF4018UL) ? "(SPI OK)" : "(!! SPI 异常)");
    printf("[OTA] erasing W25Q 1MB area (64KB blocks) ...\r\n");
    for (uint32_t a = 0; a < 0x100000UL; a += 0x10000UL)
        W25Q128_EraseBlock64K(a);
    printf("[OTA] erase done in %lu ms\r\n", (unsigned long)(HAL_GetTick() - t0));
}

/* ---------- 状态机 ---------- */
typedef enum {
    OTA_ST_IDLE = 0,        /* 等 "OTA"/"SIZE:"/"GETFW"/"CLOUD" 命令 */
    OTA_ST_SIZE,            /* 收 "SIZE:<数字>" 行 */
    OTA_ST_STREAM,          /* 串口固件流：字节进环形缓冲，poll 落盘 */
    OTA_ST_DONE             /* 收完了, 等 'R' 复位（OTA_AUTO_REBOOT=0 时） */
} ota_state_t;

static ota_state_t ota_state = OTA_ST_IDLE;
static uint8_t cmd_match = 0;           /* "OTA" 匹配进度 */
static uint8_t wifi_match = 0;          /* "GETFW" 匹配进度 */
static uint8_t cloud_match = 0;         /* "CLOUD" 匹配进度 */
static uint8_t size_match = 0;          /* "SIZE:" 匹配进度 */
static char    size_num[12];            /* SIZE 行的数字部分 */
static uint8_t size_num_cnt = 0;

static volatile uint8_t ev_ready  = 0;  /* 收到 OTA 命令 */
static volatile uint8_t ev_size   = 0;  /* SIZE 行收好，poll 里擦除+武装 */
static volatile uint8_t ev_reboot = 0;  /* 用户按 'R' */
static volatile uint8_t ev_autoreboot = 0;  /* 固件入库成功，自动复位 */

/* 串口固件流的 1KB 环形缓冲：中断写 / poll 读，115200 下 5ms 调度延迟最多来 6 字节，够用 */
#define OTA_RING_SIZE 1024U
static uint8_t           s_ring[OTA_RING_SIZE];
static volatile uint16_t s_ring_w = 0, s_ring_r = 0;
static volatile uint32_t s_ring_drop = 0;

static void ota_ring_push(uint8_t b)
{
    uint16_t nw = (uint16_t)((s_ring_w + 1) % OTA_RING_SIZE);
    if (nw != s_ring_r) { s_ring[s_ring_w] = b; s_ring_w = nw; }
    else                { s_ring_drop++; }      /* 满了丢最新，CRC 会兜底报错 */
}

static uint16_t ota_ring_pop(uint8_t *out, uint16_t max)
{
    uint16_t n = 0;
    while (n < max && s_ring_r != s_ring_w)
    {
        out[n++] = s_ring[s_ring_r];
        s_ring_r = (uint16_t)((s_ring_r + 1) % OTA_RING_SIZE);
    }
    return n;
}

static volatile uint8_t wifi_req = 0; /* 1=收到 GETFW */
static volatile uint8_t cloud_req = 0; /* 1=收到 CLOUD */

static void app_ota_wifi_run(void);         /* 前置声明 */
void app_ota_cloud_run(void);               /* 全局：MQTT 在线模式周期自动检查也调用 */
static uint8_t ota_http_send_and_collect(const char *req);   /* 前置声明 */
static void    ota_link_cleanup(void);                       /* 下载收尾：排干+关链路+探活 */

/* 复位待发查询（app_ota.h）：固件入库或用户按 R 后马上会复位 */
uint8_t app_ota_reboot_pending(void)
{
    return (ev_autoreboot || ev_reboot) ? 1 : 0;
}

/* ---------- 中断侧: 只攒字节/入环形缓冲, 不做慢操作 ---------- */
void app_ota_on_rx(uint8_t byte)
{
    switch (ota_state)
    {
    case OTA_ST_IDLE:
        /* "OTA" 命令 */
        if (byte == 'O')               cmd_match = 1;
        else if (byte == 'T' && cmd_match == 1) cmd_match = 2;
        else if (byte == 'A' && cmd_match == 2) { cmd_match = 0; ev_ready = 1; }
        else                           cmd_match = 0;

        /* "GETFW" */
        if (byte == 'G')                        wifi_match = 1;
        else if (byte == 'E' && wifi_match == 1) wifi_match = 2;
        else if (byte == 'T' && wifi_match == 2) wifi_match = 3;
        else if (byte == 'F' && wifi_match == 3) wifi_match = 4;
        else if (byte == 'W' && wifi_match == 4) { wifi_match = 0; wifi_req = 1; return; }
        else                                     wifi_match = 0;

        /* "CLOUD" */
        if (byte == 'C')                         cloud_match = 1;
        else if (byte == 'L' && cloud_match == 1) cloud_match = 2;
        else if (byte == 'O' && cloud_match == 2) cloud_match = 3;
        else if (byte == 'U' && cloud_match == 3) cloud_match = 4;
        else if (byte == 'D' && cloud_match == 4) { cloud_match = 0; cloud_req = 1; return; }
        else                                      cloud_match = 0;

        /* "SIZE:" + 数字 + \r\n —— 串口升级握手第二行 */
        if (byte == 'S')                        size_match = 1;
        else if (byte == 'I' && size_match == 1) size_match = 2;
        else if (byte == 'Z' && size_match == 2) size_match = 3;
        else if (byte == 'E' && size_match == 3) size_match = 4;
        else if (byte == ':' && size_match == 4)
        {
            size_match = 0;
            size_num_cnt = 0;
            ota_state = OTA_ST_SIZE;
            return;
        }
        else                                     size_match = 0;
        break;

    case OTA_ST_SIZE:
        if (byte >= '0' && byte <= '9')
        {
            if (size_num_cnt < sizeof(size_num) - 1)
                size_num[size_num_cnt++] = byte;
        }
        else if (byte == '\r' || byte == '\n')
        {
            if (size_num_cnt > 0)
            {
                size_num[size_num_cnt] = '\0';
                ev_size = 1;
                ota_state = OTA_ST_STREAM;      /* 先武装，等 poll 擦完再真正收 */
            }
            else ota_state = OTA_ST_IDLE;
        }
        else { size_num_cnt = 0; ota_state = OTA_ST_IDLE; }
        break;

    case OTA_ST_STREAM:
        /* 擦除未完成时 ring 还没收（armed 标志在 poll 里置位），先只武装 buffer */
        ota_ring_push(byte);
        break;

    case OTA_ST_DONE:
        if (byte == 'R' || byte == 'r') ev_reboot = 1;
        break;

    default:
        ota_state = OTA_ST_IDLE;
        break;
    }
}

/* ---------- 主循环侧: 慢操作都在这里 ---------- */
void app_ota_poll(void)
{
    static uint8_t chunk[512];

    /* -2) 固件已入库+标志已写：自动复位（无人值守，不用发 R） */
    if (ev_autoreboot) {
        ev_autoreboot = 0;
        HAL_Delay(2000);                /* 留 2 秒给串口/网络把日志发完 */
        NVIC_SystemReset();
    }

    /* -1) 用户按了 'R'：延时后复位 */
    if (ev_reboot) {
        ev_reboot = 0;
        printf("\r\n[OTA] rebooting ...\r\n");
        HAL_Delay(100);
        NVIC_SystemReset();
    }

    /* 0) 收到 OTA 命令: 走新的 SIZE 握手流程 */
    if (ev_ready) {
        ev_ready = 0;
        printf("\r\n[OTA] READY. Send text line \"SIZE:<bytes>\" first\r\n");
        printf("      e.g.  SIZE:280908\r\n");
        printf("      (the number is printed by make_ota_pkg.py / shown on the GUI)\r\n");
    }

    /* 0.5) SIZE 行收好: 校验 -> 擦除 1MB -> 武装串口流 */
    if (ev_size) {
        ev_size = 0;
        uint32_t sz = strtoul(size_num, NULL, 10);
        /* 包总长 = sz + 8；sz 是固件大小，直接按上限校验 */
        if (sz == 0 || (sz & 3UL) || sz > OTA_APP_MAX) {
            printf("[OTA] bad size %lu, send \"SIZE:<n>\" again\r\n", (unsigned long)sz);
            ota_state = OTA_ST_IDLE;
            return;
        }
        g_ota_stage = 2;
        g_ota_percent = 0;
        ota_erase_fw_area();
        ota_stream_reset();
        s_stream.active = 1;            /* 引擎武装：等包头 8 字节 */
        s_ring_r = s_ring_w = 0;
        s_ring_drop = 0;
        printf("[OTA] area erased, send ota_package.bin NOW (send file mode)\r\n");
    }

    /* 0.6) 串口流：环形缓冲批量落盘 */
    if (ota_state == OTA_ST_STREAM && s_stream.active)
    {
        uint16_t n;
        while ((n = ota_ring_pop(chunk, sizeof(chunk))) > 0)
            ota_stream_feed(chunk, n);

        if (s_ring_drop > 0) {
            printf("[OTA] ring overflow, dropped %lu bytes\r\n",
                   (unsigned long)s_ring_drop);
            s_ring_drop = 0;
        }
        if (s_stream.done) {
            if (ota_stream_finish())
            {
#if OTA_AUTO_REBOOT
                ev_autoreboot = 1;
#else
                ota_state = OTA_ST_DONE;
#endif
            }
            else
            {
                ota_state = OTA_ST_IDLE;
                g_ota_stage = 0;
            }
        }
        else if (s_stream.bad) {
            ota_state = OTA_ST_IDLE;
            g_ota_stage = 0;
        }
    }

    /* 0.7) 收到 GETFW: 走 WiFi 下载（阻塞，下载完再回外层循环） */
    if (wifi_req) {
        wifi_req = 0;
        app_ota_wifi_run();
    }

    /* 0.8) 收到 CLOUD: 走 OneNET 云端 OTA */
    if (cloud_req) {
        cloud_req = 0;
        app_ota_cloud_run();
    }
}

/* ==========================================================================
 *  阶段4：通过 ESP8266 用 HTTP GET 下载 ota_package.bin（流式）
 *  数据流: HTTP 服务器 -> 路由器/直连 -> ESP8266 -> USART3 -> 解析 +IPD
 *          -> 跳过 HTTP 头 -> 流式引擎边收边写 W25Q128
 * ========================================================================== */

typedef enum { IPD_SEEK = 0, IPD_DATA } ipd_state_t;

static ipd_state_t ipd_st;
static uint32_t    ipd_remain;              /* 本段 +IPD 还剩多少字节 */
static char        ipd_pre[16];             /* 解析 "+IPD,<id>,<len>:" 用 */
static uint8_t     ipd_pre_len;
static uint8_t     ipd_link;                /* 本段 +IPD 的链路号（0=MQTT 1=OTA） */
static uint8_t     ipd_hdr_ok;              /* 头解析成功，进入 IPD_DATA 后有效 */
static uint8_t     http_hdr[400];           /* HTTP 响应头暂存 */
static uint16_t    http_hdr_len;
static uint8_t     http_hdr_done;

/* ---- MQTT 下行暂存（双链路关键）----
 * OTA 下载独占接收缓冲期间，链路 0（MQTT）的 +IPD 数据不能扔：
 * 解析器把 +IPD,0 的载荷搬到这里，MQTT 主循环随后取走交给重组缓冲执行 */
#define MQTT_PEND_SIZE  1024
static char     s_mqtt_pend[MQTT_PEND_SIZE];
static uint16_t s_mqtt_pend_len = 0;

static void mqtt_pend_push(const uint8_t *d, uint32_t n)
{
    if (n > MQTT_PEND_SIZE - s_mqtt_pend_len - 1)
        n = MQTT_PEND_SIZE - s_mqtt_pend_len - 1;   /* 满了截断（极端情况） */
    if (n > 0)
    {
        memcpy(&s_mqtt_pend[s_mqtt_pend_len], d, n);
        s_mqtt_pend_len += (uint16_t)n;
        s_mqtt_pend[s_mqtt_pend_len] = '\0';
    }
}

/* MQTT 主循环调用：取走 OTA 期间保全下来的链路 0 数据 */
uint16_t app_ota_take_mqtt_pend(char *out, uint16_t max)
{
    uint16_t n = s_mqtt_pend_len;
    if (n > max - 1) n = (uint16_t)(max - 1);
    memcpy(out, s_mqtt_pend, n);
    out[n] = '\0';
    s_mqtt_pend_len = 0;
    return n;
}

static void ipd_reset(void)
{
    ipd_st        = IPD_SEEK;
    ipd_remain    = 0;
    ipd_pre_len   = 0;
    ipd_link      = 0;
    ipd_hdr_ok    = 0;
    http_hdr_len  = 0;
    http_hdr_done = 0;
}

/* 喂一个字节给解析器；返回 1 表示固件收齐（流式引擎 done）
 * 双链路版：+IPD,<id>,<len>:  （兼容旧单链格式 +IPD,<len>:）
 *   id=1 -> OTA HTTP 数据：跳过 HTTP 头 -> 流式引擎写 W25Q
 *   id=0 -> MQTT 下行数据：暂存进 mqtt pend，MQTT 主循环取走执行（下载期间命令不丢） */
static uint8_t ipd_feed(uint8_t b)
{
    if (ipd_st == IPD_DATA)
    {
        if (!ipd_hdr_ok)
        {
            /* 不是 OTA 链路（链路0 = MQTT）：整段暂存转发给 MQTT 主循环 */
            mqtt_pend_push(&b, 1);
        }
        else if (!http_hdr_done)
        {
            /* 还在 HTTP 响应头里：找空行 \r\n\r\n */
            if (http_hdr_len < sizeof(http_hdr) - 1) {
                http_hdr[http_hdr_len++] = b;
                http_hdr[http_hdr_len]   = '\0';
            }
            if (http_hdr_len >= 4 &&
                http_hdr[http_hdr_len - 4] == '\r' && http_hdr[http_hdr_len - 3] == '\n' &&
                http_hdr[http_hdr_len - 2] == '\r' && http_hdr[http_hdr_len - 1] == '\n') {
                http_hdr_done = 1;          /* 头结束，后面就是正文 */
            }
        }
        else
        {
            ota_stream_feed(&b, 1);
            if (s_stream.done || s_stream.bad) return 1;
        }

        if (ipd_remain > 0) ipd_remain--;
        if (ipd_remain == 0) ipd_st = IPD_SEEK;
        return 0;
    }

    /* IPD_SEEK：从文本流里找 "+IPD,<id>,<len>:" */
    if (b == '+') { ipd_pre_len = 0; ipd_pre[ipd_pre_len++] = (char)b; return 0; }
    if (ipd_pre_len == 0) return 0;              /* 普通文本，丢弃 */
    if (ipd_pre_len < sizeof(ipd_pre) - 1) ipd_pre[ipd_pre_len++] = (char)b;
    else { ipd_pre_len = 0; return 0; }
    ipd_pre[ipd_pre_len] = '\0';

    if (b == ':')
    {
        uint8_t plen = ipd_pre_len;
        ipd_pre_len = 0;
        if (strncmp(ipd_pre, "+IPD,", 5) == 0 && plen > 5)
        {
            uint32_t id = 0, n = 0;
            uint8_t  ok = 1, has_comma = 0;
            for (uint8_t i = 5; i < plen - 1; i++) {
                char c = ipd_pre[i];
                if (c == ',') { has_comma = 1; continue; }
                if (c < '0' || c > '9') { ok = 0; break; }
                if (has_comma) n  = n  * 10UL + (uint32_t)(c - '0');
                else           id = id * 10UL + (uint32_t)(c - '0');
            }
            if (ok && n > 0)
            {
                if (!has_comma) { n = id; id = ESP_LINK_OTA; }  /* 旧单链格式按 OTA 处理 */
                ipd_st     = IPD_DATA;
                ipd_remain = n;
                ipd_link   = (uint8_t)id;
                ipd_hdr_ok = (ipd_link == ESP_LINK_OTA) ? 1 : 0;
                if (!ipd_hdr_ok) http_hdr_len = 0;   /* MQTT 段不碰 HTTP 头状态 */
            }
        }
    }
    return 0;
}

/* 直连模式：模块当 AP 时用 AT+CWLIF 列出已连上的客户端，取第一个的 IP 当服务器地址
 * 返回 1=找到了并写进 out */
static uint8_t ota_find_client_ip(char *out, uint16_t outsz)
{
    char *p;
    uint16_t i = 0;

    ESP8266_ClearRx();
    ESP8266_Send("AT+CWLIF");
    if (ESP8266_WaitKeyword("OK", 3000) != 1) {
        printf(">>> AT+CWLIF timeout\r\n");
        return 0;
    }
    printf("   clients: %s\r\n", esp_rx_buf);

    p = strstr(esp_rx_buf, "192.168.");
    if (p == NULL) {
        printf(">>> no client joined this AP yet\r\n");
        return 0;
    }
    while (*p && *p != ',' && *p != '\r' && *p != '\n' && i < outsz - 1) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return (uint8_t)(i > 0);
}

/* 下载总入口：阻塞执行，结束后返回外层循环 */
static void app_ota_wifi_run(void)
{
    static char     req[256];
    char     cmd[160];
    char     host[24];

    host[0] = '\0';

    printf("\r\n\r\n========== OTA over WiFi ==========\r\n");
#if OTA_NET_MODE == 0
    printf("MODE: direct (PC joins module AP \"%s\")\r\n", HTTP_AP_SSID);
#else
    printf("MODE: router (module joins \"%s\")\r\n", OTA_WIFI_SSID);
#endif

    /* 0) 先退出 AP 服务器（CIPSERVER 和 CIPSTART 不能同时占着链路） */
    if (esp_ap_server_open) {
        ESP8266_RunCmd("close server", "AT+CIPSERVER=0", "OK", 1500);
        esp_ap_server_open = 0;     /* 模块同时只允许一个 server，关一次即可 */
    }
    ESP8266_RunCmd("multi link",  "AT+CIPMUX=1",   "OK", 2000);

#if OTA_NET_MODE == 0
    /* 1) 直连模式：模块保持 AP，从已连接客户端里找电脑 IP */
    if (ESP8266_RunCmd("ap mode", "AT+CWMODE=2", "OK", 2000) != 1) {
        printf(">>> switch to AP failed, abort.\r\n");
        return;
    }
    if (OTA_HTTP_HOST[0] != '\0') {
        strncpy(host, OTA_HTTP_HOST, sizeof(host) - 1);
        host[sizeof(host) - 1] = '\0';
        printf("   server = %s (fixed in app_config.h)\r\n", host);
    } else {
        if (!ota_find_client_ip(host, sizeof(host))) {
            printf(">>> cannot find PC IP. Join WiFi \"%s\" (pwd %s) with the PC first,\r\n",
                   HTTP_AP_SSID, HTTP_AP_PWD);
            printf("    or set OTA_HTTP_HOST in app_config.h.\r\n");
            return;
        }
        printf("   server = %s (from AT+CWLIF)\r\n", host);
    }
#else
    /* 1) 路由器模式：切 STA 并连路由器 */
    if (ESP8266_RunCmd("station mode", "AT+CWMODE=1", "OK", 2000) != 1) {
        printf(">>> switch to STA failed, abort.\r\n");
        return;
    }
    snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", OTA_WIFI_SSID, OTA_WIFI_PWD);
    if (ESP8266_RunCmd("join ap", cmd, "OK", 20000) != 1) {
        printf(">>> join AP failed. 2.4G only, check SSID/password.\r\n");
        return;
    }
    ESP8266_RunCmd("local ip", "AT+CIFSR", "OK", 2000);
    strncpy(host, OTA_HTTP_HOST, sizeof(host) - 1);
    host[sizeof(host) - 1] = '\0';
    if (host[0] == '\0') {
        printf(">>> OTA_HTTP_HOST is empty, set the PC IPv4 in app_config.h.\r\n");
        return;
    }
#endif

    printf("GET http://%s:%d%s\r\n", host, OTA_HTTP_PORT, OTA_HTTP_PATH);

    /* 2) 连 HTTP 服务器 + 下载入库（链路 1，GETFW 与云端 OTA 共用） */
    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=%d,\"TCP\",\"%s\",%d", ESP_LINK_OTA, host, OTA_HTTP_PORT);
    if (ESP8266_RunCmd("tcp connect", cmd, "OK", 10000) != 1) {
        printf(">>> connect to %s:%d failed. firewall? server running?\r\n",
               host, OTA_HTTP_PORT);
        return;
    }

    /* 3) 拼 HTTP GET 请求 */
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
             OTA_HTTP_PATH, host, OTA_HTTP_PORT);

    /* 4) 发请求 + 流式入库 */
    ota_http_send_and_collect(req);
    ota_link_cleanup();

    ESP8266_Send("AT+CIPCLOSE=1");
    printf("\r\n>>> WiFi OTA flow finished.\r\n");
}

/* ==========================================================================
 *  阶段5：OneNET 云端 OTA
 *
 *  平台侧（控制台）:
 *    增值服务 -> OTA升级 -> 添加升级包(完整包, 目标版本 V2.0)
 *              -> 新建升级任务(升级前版本 V1.0 -> 目标 V2.0, 勾选设备)
 *  设备侧:
 *    1. TCP 连 iot-api.heclouds.com:80
 *    2. POST /fuse-ota/{pid}/{dev}/version       上报当前固件版本
 *    3. GET  /fuse-ota/{pid}/{dev}/check         查升级任务(平台回 target/tid/size)
 *    4. GET  /fuse-ota/{pid}/{dev}/{tid}/download 整包下载(内容就是 ota_package.bin)
 *    5. 流式写 W25Q + 置标志 -> 上报 target 版本关单 -> 自动复位 -> Bootloader 搬运
 * ========================================================================== */

/* 发一个 HTTP 请求并等 JSON 响应里的关键词，响应留在 esp_rx_buf 里 */
static uint8_t cloud_http_json(const char *req, const char *key, uint32_t tmo)
{
    char cmd[64];
    char *p;

    ESP8266_StashRx();
    snprintf(cmd, sizeof(cmd), "AT+CIPSEND=%d,%d", ESP_LINK_OTA, (int)strlen(req));
    ESP8266_Send(cmd);
    if (ESP8266_WaitKeyword(">", 3000) != 1) {
        printf(">>> no '>' prompt\r\n");
        return 0;
    }
    ESP8266_SendRaw((const uint8_t *)req, (uint16_t)strlen(req));
    if (ESP8266_WaitKeyword("SEND OK", 5000) != 1) {
        printf(">>> no 'SEND OK'\r\n");
        return 0;
    }
    if (ESP8266_WaitKeyword(key, tmo) != 1) {
        printf(">>> no '%s' in reply (timeout)\r\n", key);
        return 0;
    }
    p = strstr(esp_rx_buf, "{\"");          /* 跳过 HTTP 头只打 JSON 部分 */
    printf("   reply: %s\r\n", (p != NULL) ? p : esp_rx_buf);
    return 1;
}

/* 连接链路 1 前先强制关一次残留连接：
 * 服务器 Connection:close 断开后，ESP8266 固件有时不立即释放链路状态，
 * 紧接着 CIPSTART 会回 "ALREADY CONNECTED"+ERROR（实测 2026-10-27 必现，
 * 导致 OTA 卡在 0%，连下载都进不去）。这里先 CIPCLOSE 兜底（本来就没
 * 连接时模块回 ERROR 也无所谓），CIPSTART 失败再关一次重试第二遍 */
static uint8_t ota_tcp_connect(const char *cmd)
{
    ESP8266_RunCmd("pre close", "AT+CIPCLOSE=1", "OK", 2000);
    osDelay(100);
    if (ESP8266_RunCmd("tcp connect", cmd, "OK", 15000) == 1) return 1;
    ESP8266_RunCmd("tcp close", "AT+CIPCLOSE=1", "OK", 2000);
    osDelay(300);
    return ESP8266_RunCmd("tcp connect", cmd, "OK", 15000);
}

/* 云端 OTA 总入口（app_ota.h 有原型：MQTT 在线模式的自动检查也调用） */
void app_ota_cloud_run(void)
{
    static char req[512];
    char     body[64];
    char     cmd[160];
    char     target_ver[16];            /* 平台下发的目标版本号(如 V2.0) */
    char    *p;
    uint32_t tid = 0, fsize = 0;
    int      blen;

    printf("\r\n\r\n========== OTA from OneNET Cloud ==========\r\n");
    printf("pid=%s  dev=%s  ver=%s\r\n", ONENET_PID, ONENET_DEV, OTA_DEV_VERSION);
    g_ota_stage = 1;    /* GUI：检查任务中 */

    /* 0) 退 AP 服务器；多连接模式 CIPMUX=1 已由 mqtt_connect 设好，链路存在时
     *    模块会拒绝重复设置（link is builded），这里不再发，免得日志刷 ERROR */
    if (esp_ap_server_open) {
        ESP8266_RunCmd("close server", "AT+CIPSERVER=0", "OK", 1500);
        esp_ap_server_open = 0;
    }

    /* 1) STA 连路由器/热点（连云必须走外网）；已入网则跳过耗时的 CWJAP 重新关联 */
    if (ESP8266_RunCmd("station mode", "AT+CWMODE=1", "OK", 2000) != 1) {
        printf(">>> switch to STA failed, abort.\r\n");
        return;
    }
    /* 已入网（STAIP 非 0.0.0.0）才跳过 CWJAP；刚切 STA 还没入网时 IP 是 0.0.0.0，必须入网 */
    if (!ESP8266_RunCmd("check ip", "AT+CIFSR", "STAIP", 2000) ||
        strstr(esp_rx_buf, "STAIP,\"0.0.0.0\"") != NULL) {
        snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", OTA_WIFI_SSID, OTA_WIFI_PWD);
        if (ESP8266_RunCmd("join ap", cmd, "OK", 25000) != 1) {
            printf(">>> join AP failed. 2.4G only, check SSID/password.\r\n");
            return;
        }
    }
    ESP8266_RunCmd("local ip", "AT+CIFSR", "OK", 2000);

    /* 2) 连 OneNET 的 OTA 服务器（域名由模块解析，走链路 1） */
    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=%d,\"TCP\",\"%s\",%d", ESP_LINK_OTA, OTA_CLOUD_HOST, OTA_CLOUD_PORT);
    if (ESP8266_RunCmd("tcp connect", cmd, "OK", 15000) != 1) {
        printf(">>> connect to %s:%d failed\r\n", OTA_CLOUD_HOST, OTA_CLOUD_PORT);
        return;
    }

    /* 3) 上报当前固件版本 */
    blen = snprintf(body, sizeof(body),
                    "{\"s_version\":\"%s\",\"f_version\":\"%s\"}",
                    OTA_DEV_VERSION, OTA_DEV_VERSION);
    snprintf(req, sizeof(req),
             "POST /fuse-ota/%s/%s/version HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Authorization: %s\r\n"
             "Content-Type: application/json\r\n"
             "Content-Length: %d\r\n"
             "Connection: close\r\n"
             "\r\n"
             "%s",
             ONENET_PID, ONENET_DEV, OTA_CLOUD_HOST, OTA_CLOUD_TOKEN, blen, body);
    printf("[version] report %s ...\r\n", OTA_DEV_VERSION);
    if (!cloud_http_json(req, "request_id", 8000)) {
        ESP8266_Send("AT+CIPCLOSE=1");
        return;
    }
    if (strstr(esp_rx_buf, "\"code\":0") == NULL) {
        printf(">>> version report rejected (check OTA_CLOUD_TOKEN)\r\n");
        ESP8266_Send("AT+CIPCLOSE=1");
        return;
    }

    /* 4) 查升级任务（上一步 Connection:close 服务器已断开，重连） */
    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=%d,\"TCP\",\"%s\",%d", ESP_LINK_OTA, OTA_CLOUD_HOST, OTA_CLOUD_PORT);
    if (ESP8266_RunCmd("tcp connect", cmd, "OK", 15000) != 1) {
        printf(">>> reconnect failed\r\n");
        return;
    }
    snprintf(req, sizeof(req),
             "GET /fuse-ota/%s/%s/check?type=1&version=%s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Authorization: %s\r\n"
             "Connection: close\r\n"
             "\r\n",
             ONENET_PID, ONENET_DEV, OTA_DEV_VERSION, OTA_CLOUD_HOST, OTA_CLOUD_TOKEN);
    printf("[check] looking for upgrade task ...\r\n");
    if (!cloud_http_json(req, "request_id", 8000)) {
        ESP8266_Send("AT+CIPCLOSE=1");
        g_ota_stage = 0;
        return;
    }
    if (strstr(esp_rx_buf, "not exist") != NULL) {
        printf("   -> no upgrade task. Create one on the OneNET console first.\r\n");
        ESP8266_Send("AT+CIPCLOSE=1");
        g_ota_stage = 0;
        return;
    }
    p = strstr(esp_rx_buf, "\"tid\":");
    if (p != NULL) tid = strtoul(p + 6, NULL, 10);
    p = strstr(esp_rx_buf, "\"size\":");
    if (p != NULL) fsize = strtoul(p + 7, NULL, 10);
    if (tid == 0 || fsize == 0 || fsize > OTA_APP_MAX) {
        printf(">>> task info bad (tid=%lu size=%lu)\r\n",
               (unsigned long)tid, (unsigned long)fsize);
        ESP8266_Send("AT+CIPCLOSE=1");
        g_ota_stage = 0;
        return;
    }
    printf("   -> task found: tid=%lu, file=%lu bytes\r\n",
           (unsigned long)tid, (unsigned long)fsize);
    g_ota_stage = 2;    /* GUI：下载中 */
    g_ota_percent = 0;

    /* 记下平台要求的目标版本号，升级完成后上报给平台关单
     * （esp_rx_buf 会被后面的 AT 命令覆盖，必须现在拷走） */
    target_ver[0] = '\0';
    p = strstr(esp_rx_buf, "\"target\":\"");
    if (p != NULL) {
        char *q = strchr(p + 10, '"');
        if (q != NULL && (q - (p + 10)) < (int)sizeof(target_ver) - 1) {
            memcpy(target_ver, p + 10, q - (p + 10));
            target_ver[q - (p + 10)] = '\0';
        }
    }
    printf("   -> target version: %s\r\n",
           (target_ver[0] != '\0') ? target_ver : "(unknown)");

    /* 5) 重连后整包下载（流式写 W25Q），后面与 GETFW 完全相同 */
    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=%d,\"TCP\",\"%s\",%d", ESP_LINK_OTA, OTA_CLOUD_HOST, OTA_CLOUD_PORT);
    if (ESP8266_RunCmd("tcp connect", cmd, "OK", 15000) != 1) {
        printf(">>> reconnect failed\r\n");
        return;
    }
    snprintf(req, sizeof(req),
             "GET /fuse-ota/%s/%s/%lu/download HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Authorization: %s\r\n"
             "Connection: close\r\n"
             "\r\n",
             ONENET_PID, ONENET_DEV, (unsigned long)tid, OTA_CLOUD_HOST, OTA_CLOUD_TOKEN);

    /* 收齐后自动置标志；OTA_AUTO_REBOOT 时 2 秒后复位。
     * 所以要趁复位前把"新版本号"报给平台, 平台才会把任务标成"升级成功" */
    {
        /* 下载最多试 3 次：DMA 接收后丢字节理论上归零，留 3 次只是保险 */
        uint8_t dl_ok = 0;
        for (uint8_t attempt = 0; attempt < 3 && !dl_ok; attempt++)
        {
            if (attempt > 0)
            {
                printf("[OTA] retry download (attempt %u/3) ...\r\n", attempt + 1);
                if (!ota_tcp_connect(cmd)) {
                    printf(">>> reconnect failed\r\n");
                    break;
                }
            }
            dl_ok = ota_http_send_and_collect(req);
            ota_link_cleanup();
        }

    if (dl_ok && target_ver[0] != '\0')
    {
        g_ota_stage = 3;    /* GUI：下载完成（接下来自动复位） */
        /* 6) 上报目标版本号 = 告诉平台"我已经升到 V2.0 了" -> 任务关闭 */
        snprintf(cmd, sizeof(cmd), "AT+CIPSTART=%d,\"TCP\",\"%s\",%d", ESP_LINK_OTA, OTA_CLOUD_HOST, OTA_CLOUD_PORT);
        if (ESP8266_RunCmd("tcp connect", cmd, "OK", 15000) == 1) {
            blen = snprintf(body, sizeof(body),
                            "{\"s_version\":\"%s\",\"f_version\":\"%s\"}",
                            target_ver, target_ver);
            snprintf(req, sizeof(req),
                     "POST /fuse-ota/%s/%s/version HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Authorization: %s\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %d\r\n"
                     "Connection: close\r\n"
                     "\r\n"
                     "%s",
                     ONENET_PID, ONENET_DEV, OTA_CLOUD_HOST, OTA_CLOUD_TOKEN, blen, body);
            printf("[version] report %s (close upgrade task) ...\r\n", target_ver);
            (void)cloud_http_json(req, "request_id", 8000);
        }
    }
    }   /* end 下载重试块 */

    ESP8266_Send("AT+CIPCLOSE=1");
    printf("\r\n>>> Cloud OTA flow finished.\r\n");
}

/* 下载收尾（GETFW / CLOUD 共用），不做这步会"假离线"：
 * 1) 下载不完整时模块可能还在吐链路 1 的残余 +IPD，若不排干，
 *    后续所有 AT 应答都会被数据流淹没 -> CIPSEND 全部 no '>' prompt，
 *    MQTT 上报/心跳全挂，平台显示设备离线（实测 2026-10-27 踩过）
 * 2) 复位 +IPD 解析器状态，关链路 1
 * 3) 用 AT 探针确认模块活着，死了就大声报警（MQTT 侧按失联逻辑自愈） */
static void ota_link_cleanup(void)
{
    static char sink[128];
    uint32_t last = HAL_GetTick();

    printf("[OTA] cleanup: drain link-1 ...\r\n");
    for (;;)
    {
        uint16_t n;
        ESP8266_StashRx();                              /* rx 缓冲 -> stash */
        n = ESP8266_TakeStash(sink, sizeof(sink));      /* 取出即丢 */
        if (n > 0) last = HAL_GetTick();                /* 有残余就刷新静默计时 */
        else if (HAL_GetTick() - last >= 1000UL) break; /* 静默 1 秒 = 干净 */
        if (HAL_GetTick() - last >= 8000UL) break;      /* 8 秒兜底 */
        osDelay(20);
    }
    ipd_reset();
    ESP8266_RunCmd("ota close", "AT+CIPCLOSE=1", "OK", 3000);
    if (ESP8266_RunCmd("at alive", "AT", "OK", 2000) != 1)
        printf(">>> WARNING: AT channel not alive after OTA! MQTT will re-connect by itself.\r\n");
}

/* 发 HTTP 请求并流式收完整升级包（GETFW 和 CLOUD 共用）
 * 流程: 擦固件区 -> CIPSEND -> 原样发请求 -> 解析 "+IPD,<len>:" 流
 *       -> 跳过 HTTP 头 -> 流式引擎边收边写 W25Q -> CRC 校验 -> 置标志
 * 返回 1 = 固件已入库且升级标志已写（OTA_AUTO_REBOOT 时随后自动复位） */
static uint8_t ota_http_send_and_collect(const char *req)
{
    /* v3: 纯 CPU 中转缓冲，放 CCM（主 SRAM 给 DMA 环让位）。
     * DMA 模式下 esp_rx_buf 只会被本任务的 PollRx 追加，本循环在
     * 下一次 PollRx 之前原地解析完再清零，因此可以直接原地解析免拷贝；
     * 保留 tmp 缓冲是为了逻辑直观（一次排水整块处理） */
    static uint8_t  tmp[ESP_RX_BUF_SIZE] __attribute__((section(".ccmram"), zero_init));
    char     cmd[64];
    uint32_t last;

    /* 擦除必须发生在 GET 请求之前：擦 1MB 要 2~3 秒，
     * 期间链路上不能有数据，否则 2KB 的模块接收缓冲必溢出 */
    g_ota_stage = 2;
    g_ota_percent = 0;
    ota_erase_fw_area();
    ota_stream_reset();
    s_stream.active = 1;

    ESP8266_StashRx();
    printf("\r\n[send get] %d bytes\r\n", (int)strlen(req));
    snprintf(cmd, sizeof(cmd), "AT+CIPSEND=%d,%d", ESP_LINK_OTA, (int)strlen(req));
    ESP8266_Send(cmd);
    if (ESP8266_WaitKeyword(">", 3000) != 1) {
        printf(">>> no '>' prompt, module refused CIPSEND\r\n");
        ota_stream_reset();
        return 0;
    }
    ESP8266_SendRaw((const uint8_t *)req, (uint16_t)strlen(req));
    if (ESP8266_WaitKeyword("SEND OK", 5000) != 1) {
        printf(">>> no 'SEND OK', request not sent\r\n");
        ota_stream_reset();
        return 0;
    }

    /* 4) 收数据：一边解析 +IPD 一边流式入库 */
    ipd_reset();
    last = HAL_GetTick();
    printf("[download] ");
    {
        uint8_t cl_printed = 0;
    while (1)
    {
        uint16_t n = 0, i;
        uint8_t  done = 0;

        ESP8266_PollRx();               /* v3: DMA 环 -> esp_rx_buf，必须在读取前排水 */
        __disable_irq();
        if (esp_rx_len > 0) {
            n = esp_rx_len;
            if (n > ESP_RX_BUF_SIZE) n = ESP_RX_BUF_SIZE;
            memcpy(tmp, esp_rx_buf, n);
            esp_rx_len  = 0;
            esp_rx_buf[0] = '\0';
        }
        __enable_irq();

        /* 上层缓冲溢出 = 铁定丢字节，+IPD 必失步，立刻放弃本轮去重试，
         * 别再干等 30 秒静默超时（DMA 模式下这是 2 级防线，正常不会发生） */
        if (esp_rx_overflow) {
            esp_rx_overflow = 0;
            printf("\r\n[OTA] rx buffer OVERFLOW, data lost -> restart download\r\n");
            break;
        }

        if (n > 0)
        {
            last = HAL_GetTick();
            for (i = 0; i < n; i++) {
                if (ipd_feed(tmp[i])) { done = 1; break; }
            }
            /* HTTP 头解析完第一件事：看服务器声明的正文长度。
             * 平台文件 = ota_package.bin 全文（含 8 字节包头），所以
             * 期望值 = 包头里的固件大小 + 8，对上了才说明平台没截断 */
            if (http_hdr_done && !cl_printed) {
                char *cl = strstr((char *)http_hdr, "Content-Length:");
                cl_printed = 1;
                if (cl) {
                    uint32_t v = strtoul(cl + 15, NULL, 10);
                    uint32_t expect = s_stream.size + 8UL;
                    printf("\r\n[download] server Content-Length: %lu, package expects %lu%s",
                           (unsigned long)v, (unsigned long)expect,
                           (v && v != expect) ? "  !!! MISMATCH !!!\r\n" : "  (OK)\r\n");
                }
            }
            /* 每 16KB 打一个点，让你知道在动 */
            if (s_stream.size > 0 && s_stream.got - (s_stream.got % 16384UL) >= 16384UL) {
                static uint32_t last_mark = 0;
                if (s_stream.got - last_mark >= 16384UL) {
                    last_mark = s_stream.got;
                    printf(".");
                }
            }
            if (done) break;
        }

        /* 包头非法（多半拿到的是 404 页面）或 30 秒没新数据，就收工。
         * （6 秒太短：CDN/服务器中途停顿超过 6 秒会被误判为下载结束） */
        if (s_stream.bad) break;
        if (HAL_GetTick() - last > 30000UL) break;
        osDelay(1);     /* RTOS: 让出 CPU */
    }
    }
    printf("\r\n");

    /* 5) 收齐了就收尾（CRC 比对 + 写标志） */
    if (s_stream.done)
    {
        printf("[download] got %lu bytes\r\n", (unsigned long)s_stream.size);
        if (ota_stream_finish()) {
#if OTA_AUTO_REBOOT
            ev_autoreboot = 1;          /* 无人值守：2 秒后自动重启升级 */
#endif
            return 1;
        }
        g_ota_stage = 0;
        return 0;
    }
    else
    {
        /* HTTP 状态不是 200，说明服务器给的是错误页（路径不对 / 文件名不匹配） */
        if (strstr((char *)http_hdr, " 200 ") == NULL) {
            printf("[OTA] server reply is not 200. Check the URL/path and file name.\r\n");
        } else if (s_stream.bad) {
            printf("[OTA] body is not a valid package (size/crc header bad).\r\n");
        } else {
            printf("[OTA] download incomplete (%lu/%lu), try again\r\n",
                   (unsigned long)(s_stream.got + s_stream.wbuf_cnt),
                   (unsigned long)(s_stream.size ? s_stream.size : 0));
        }
        ota_stream_reset();
        g_ota_stage = 0;
        return 0;
    }
}

/* ==================================================================
 * FreeRTOS 阶段3B：OTA 独立任务 + 事件组
 *
 * 为什么用事件组而不是标志位：
 *   MQTT 循环（跑在 mainTask 里）和 OTA 任务是两个执行流，共用一个
 *   ESP8266。单连接模式下 MQTT 必须先断链"让位"，OTA 查完任务再交还。
 *   这一来一回的握手用事件组两个 bit 表达，替代轮询/延时等土办法：
 *     BIT0 EV_MQTT_YIELD : MQTT 已断链，通道让给你了 -> OTA 任务开工
 *     BIT1 EV_OTA_DONE   : OTA 检查结束             -> MQTT 可以重连
 * ================================================================== */
#define EV_MQTT_YIELD   (1U << 0)
#define EV_OTA_DONE     (1U << 1)

static osEventFlagsId_t s_ota_ev = NULL;   /* 事件组句柄 */
static osThreadId_t     s_ota_thread = NULL;

static const osThreadAttr_t ota_task_attr = {
    .name = "otaTask", .stack_size = 3072,
    .priority = (osPriority_t) osPriorityNormal,
};

/* OTA 任务：一生只做一件事——等事件、干活、报告完成，然后继续等 */
static void ota_task(void *argument)
{
    (void)argument;
    printf("[ota] task ready, waiting event ...\r\n");

    for (;;)
    {
        /* 阻塞等 BIT0：MQTT 没让位就一直睡，不占 CPU（事件组的核心用法） */
        uint32_t flags = osEventFlagsWait(s_ota_ev, EV_MQTT_YIELD,
                                          osFlagsWaitAny, osWaitForever);
        if (flags & EV_MQTT_YIELD)
        {
            printf("[ota] event received, running cloud check ...\r\n");
            app_ota_cloud_run();                    /* 查任务/下载/入库（可能复位） */
            osEventFlagsSet(s_ota_ev, EV_OTA_DONE); /* 通知 MQTT：干完了 */
        }
    }
}

/* 建事件组 + OTA 任务：在 MX_FREERTOS_Init（调度器启动前）调用 */
void app_ota_task_create(void)
{
    s_ota_ev = osEventFlagsNew(NULL);
    if (s_ota_ev == NULL)
    {
        printf("[ota] event group create FAILED\r\n");
        return;
    }
    s_ota_thread = osThreadNew(ota_task, NULL, &ota_task_attr);
    printf("[ota] event group + task %s\r\n",
           (s_ota_thread != NULL) ? "created" : "create FAILED");
}

/* MQTT 侧调用：已断链，放行 OTA 任务开工 */
void app_ota_request_slot(void)
{
    if (s_ota_ev != NULL)
        osEventFlagsSet(s_ota_ev, EV_MQTT_YIELD);
}

/* MQTT 侧调用：等 OTA 任务干完。返回 1=完成  0=超时（照样可以重连） */
uint8_t app_ota_wait_done(uint32_t timeout_ms)
{
    uint32_t flags;
    if (s_ota_ev == NULL) return 1;    /* 没建过任务组（非RTOS场景），不拦 */

    flags = osEventFlagsWait(s_ota_ev, EV_OTA_DONE, osFlagsWaitAny, timeout_ms);
    return (flags & EV_OTA_DONE) ? 1 : 0;
}

/* ---------- GUI 数据接口（阶段4） ---------- */

/* guiTask 周期调用：拿 OTA 状态给界面刷进度条/状态文字 */
void app_ota_gui_status(uint8_t *stage, uint8_t *percent)
{
    if (stage)   *stage   = g_ota_stage;
    if (percent) *percent = g_ota_percent;
}

/* GUI"检查更新"按钮：置请求标志，MQTT 循环下一圈立即触发事件组检查 */
void app_ota_manual_check(void)
{
    ota_manual_req = 1;
}
