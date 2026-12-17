/**
  * @file    app_ota.h
  * @brief   OTA 阶段3：App 内固件接收（串口模拟，后续换 ESP8266 HTTP）
  */
#ifndef __APP_OTA_H
#define __APP_OTA_H

#include <stdint.h>

/* USART1 每收到一个字节由中断分发器调用 */
void app_ota_on_rx(uint8_t byte);

/* 在主循环/web 循环里周期调用：擦 Flash、写 W25Q128 都在这里做 */
void app_ota_poll(void);

/* 云端 OTA 全流程（阻塞）：连路由器 -> 上报版本 -> 查任务 -> 下载入库(+关单上报)
 * 串口发 "CLOUD" 走这里；MQTT 在线模式的周期自动检查也复用它
 * 返回 1 = 查到了任务并完成下载（马上会自动复位升级） */
void app_ota_cloud_run(void);

/* 1 = 固件已入库/用户已请求复位，马上会 NVIC_SystemReset（外层别再做多余动作） */
uint8_t app_ota_reboot_pending(void);

/* ---- FreeRTOS 阶段3B：OTA 独立任务 + 事件组握手 ----
 * 双链路版：MQTT 链路 0 全程在线，OTA 查任务/下载走链路 1。
 * MQTT 循环每 60 秒：app_ota_request_slot() 放行 OTA 任务（并暂停使用模块）
 * → app_ota_wait_done() 等它干完 → 继续上报/下发，无需重连。
 * 事件组两个 bit：MQTT让位(=暂停发送) / OTA完成，跨任务同步全靠它 */
void     app_ota_task_create(void);                  /* 建事件组 + ota_task */
void     app_ota_request_slot(void);                 /* MQTT侧：放行 OTA 任务开工 */
uint8_t  app_ota_wait_done(uint32_t timeout_ms);     /* MQTT侧：等 OTA 干完(1=完成) */

/* OTA 检查/下载期间链路 0（MQTT）的 +IPD 数据暂存缓冲，
 * MQTT 主循环取走后交给下行重组缓冲执行（下载期间云端命令不丢） */
uint16_t app_ota_take_mqtt_pend(char *out, uint16_t max);

/* ---- GUI 数据接口（阶段4，guiTask 调用） ---- */
void app_ota_gui_status(uint8_t *stage, uint8_t *percent);  /* OTA进度: stage 0空闲/1检查/2下载/3完成 */
void app_ota_manual_check(void);                            /* GUI按钮: 请求立即检查更新 */

#endif /* __APP_OTA_H */
