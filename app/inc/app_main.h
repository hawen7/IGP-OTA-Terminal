/**
  * @file    app_main.h
  * @brief   业务层入口：app_init() / app_loop()
  */
#ifndef __APP_MAIN_H
#define __APP_MAIN_H

#include "main.h"

void app_init(void);   /* 上电初始化（VTOR/串口中断），不再进死循环 */
void app_loop(void);   /* 保留：非 RTOS 模式的主循环周期任务 */
void app_rtos_init(void);  /* FreeRTOS 模式：创建业务主任务，freertos.c 里调用 */

#endif /* __APP_MAIN_H */
