/**
  * @file    app_esp_debug.h
  * @brief   ESP8266 调试功能：AT 自检流程 + 手动敲指令模式
  */
#ifndef __APP_ESP_DEBUG_H
#define __APP_ESP_DEBUG_H

#include "main.h"

extern volatile uint8_t esp_manual_mode;   /* 1=手动调试模式 */

void app_esp_debug_on_rx(uint8_t b);       /* 中断分发器把 USART1 字节送进来 */
void ESP8266_Test_Run(void);               /* AT 自检 + 进手动模式（不返回） */
void ESP8266_ManualMode(void);

#endif /* __APP_ESP_DEBUG_H */
