/**
  * @file    bsp_dht11.h
  * @brief   DHT11 温湿度传感器驱动（单总线，DATA=PG9，板载 4.7K 上拉）
  *
  *  用法：
  *    DHT11_Init();
  *    int32_t t, h;
  *    if (DHT11_Read(&t, &h) == 0)    t=253 表示 25.3 摄氏度，h=602 表示 60.2%
  *    返回 0=成功  -11/-12/-13/-14/-15=时序超时(步骤1~5)  -20=校验和错误
  *  注意：DHT11 采样率 1Hz，两次 Read 间隔不要小于 1.2s
  */
#ifndef __BSP_DHT11_H
#define __BSP_DHT11_H

#include "main.h"

void DHT11_Init(void);                                   /* GPIO + DWT 初始化 */
int  DHT11_Read(int32_t *temp_x10, int32_t *hum_x10);    /* 0=OK，值均为 x10 */

#endif /* __BSP_DHT11_H */
