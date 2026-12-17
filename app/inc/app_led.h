/**
  * @file    app_led.h
  * @brief   LED 统一控制入口（网页 / 按键 / Modbus 都调这里，不再直接写 GPIO）
  */
#ifndef __APP_LED_H
#define __APP_LED_H

#include "main.h"

void    app_led_set(uint8_t on);   /* 1=亮  0=灭（板载 LED 低电平点亮） */
uint8_t app_led_get(void);         /* 1=亮  0=灭 */
void    app_led_toggle(void);

#endif /* __APP_LED_H */
