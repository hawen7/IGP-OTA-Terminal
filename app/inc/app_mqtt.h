/**
  * @file    app_mqtt.h
  * @brief   OneNET 云平台 MQTT 客户端（走 ESP8266 AT 透传）
  *          串口发文本 "MQTT" 触发：连路由器 -> 连 OneNET -> 周期上报属性
  */
#ifndef __APP_MQTT_H
#define __APP_MQTT_H

#include "main.h"

void app_mqtt_on_rx(uint8_t b);     /* 中断里喂字节，匹配 "MQTT" 命令 */
void app_mqtt_poll(void);           /* 主循环里调用，处理启动请求 */
void app_mqtt_run(void);            /* 阻塞运行：连云 + 上报循环（进去不回来） */

uint8_t app_mqtt_is_active(void);   /* 1 = MQTT 在线循环正在运行 */
void app_mqtt_autostart(void);      /* 置启动标志（开机自动上云/失败重试用） */

/* ---- GUI 数据接口（阶段4） ---- */
uint8_t app_mqtt_online(void);      /* 1 = OneNET 已在线(CONNACK) */
void    app_mqtt_pub_now(void);     /* GUI"上报数据"按钮：立即发布一次 */
uint32_t app_mqtt_pub_count(void);  /* 累计上报次数（GUI 显示用） */

#endif /* __APP_MQTT_H */
