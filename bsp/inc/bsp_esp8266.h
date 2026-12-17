/**
  * @file    bsp_esp8266.h
  * @brief   ESP-01S 驱动（USART3 + PF6 CH_PD + PF7 RST）
  *
  *  v2 双链路说明（CIPMUX=1 常开）：
  *    链路 0 = MQTT 常驻（上报/下发/心跳，永不断开）
  *    链路 1 = OTA HTTP 专用（查任务/下载/关单，用完即关）
  *    AP 网页服务器模式的动态链路号沿用 +IPD,<id> 里的 id
  */
#ifndef __BSP_ESP8266_H
#define __BSP_ESP8266_H

#include "main.h"
#include "usart.h"      /* huart3：由 CubeMX 生成（IGP.ioc 已加 USART3） */

/* ---- 硬件连接（原理图 J8 插座）---- */
#define ESP_CHPD_Pin        GPIO_PIN_6      /* PF6 = CH_PD */
#define ESP_CHPD_Port       GPIOF
#define ESP_RST_Pin         GPIO_PIN_7      /* PF7 = RST */
#define ESP_RST_Port        GPIOF

/* ---- TCP 链路号（CIPMUX=1 多连接模式）---- */
#define ESP_LINK_MQTT       0               /* 链路0：MQTT 常驻 */
#define ESP_LINK_OTA        1               /* 链路1：OTA HTTP 专用 */

/* ---- 收发缓冲 ----
 * esp_rx_buf 加大到 8KB：460800 波特率 ≈ 46KB/s，W25Q 落盘一次要阻塞几十 ms，
 * 缓冲必须能扛住最长的落盘窗口（8KB ≈ 175ms），否则丢字节 -> +IPD 失步 */
#define ESP_RX_BUF_SIZE     8192
#define ESP_TX_TIMEOUT      1000

/* 模块串口 = USART3，由 CubeMX 的 MX_USART3_UART_Init() 初始化（生成 huart3）。
 * 用宏兼容旧代码里所有 &esp_huart 引用，应用层零改动 */
#define esp_huart huart3

extern char               esp_rx_buf[ESP_RX_BUF_SIZE];
extern volatile uint16_t  esp_rx_len;
extern volatile uint8_t   esp_rx_overflow;
extern volatile uint8_t   esp_ap_server_open;     /* 1=AP TCP服务器开着 0=已关 */

/* ---- 初始化与控制 ---- */
void     ESP8266_PortInit(void);      /* PF6/PF7 拉高 + 启动 USART3 RX 循环 DMA */
void     ESP8266_HardReset(void);     /* 用 PF7 硬复位模块 */
void     ESP8266_Init(void);          /* 清缓冲 + 启动 DMA 接收 */
void     ESP8266_ClearRx(void);

/* ---- DMA 接收排水（v3 核心）----
 * USART3 RX 改为 DMA1 循环缓冲后，字节由硬件搬运、永不溢出；
 * CPU 侧调用本函数把 DMA 环里"新到的字节"追加进 esp_rx_buf。
 * 所有等待/读取 esp_rx_buf 的地方都必须周期性调用它：
 *   ESP8266_WaitKeyword() 内部已自动调用；OTA 下载循环等自旋处需自行调用 */
void     ESP8266_PollRx(void);

/* ---- 下行数据保全（修 ClearRx 丢包）----
 * 问题：mqtt_send_pkt()/RunCmd() 发送前无条件 ClearRx，会把"已到达还没处理"
 *       的云端命令擦掉 -> 平台等不到 set_reply 报 10411，灯也没反应。
 * 用法：发送前调 ESP8266_StashRx() 代替 ClearRx()，数据被搬进保全缓冲；
 *       MQTT 主循环用 ESP8266_TakeStash() 取走继续解析，一条不丢 */
void     ESP8266_StashRx(void);
uint16_t ESP8266_TakeStash(char *out, uint16_t max);   /* 返回取到的字节数(0=无) */

/* ---- 收发 ---- */
void     ESP8266_Send(const char *cmd);
void     ESP8266_SendRaw(const uint8_t *buf, uint16_t len);   /* 原样发，不补 \r\n（CIPSEND 用） */
void     ESP8266_SetBaud(uint32_t baud);
void     ESP8266_SpeedUp(void);       /* 协商把链路提到 460800（失败自动回 115200） */
int      ESP8266_WaitKeyword(const char *key, uint32_t timeout_ms);
int      ESP8266_RunCmd(const char *title, const char *cmd, const char *expect, uint32_t timeout_ms);
uint32_t ESP8266_AutoBaud(void);

/* ---- 供中断分发器调用（USART3，CubeMX 生成 USART3_IRQHandler 后转发到这里）---- */
void     ESP8266_OnRxIsr(void);
void     ESP8266_OnError(void);

#endif /* __BSP_ESP8266_H */
