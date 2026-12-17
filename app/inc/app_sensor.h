/**
  * @file    app_sensor.h
  * @brief   FreeRTOS 阶段1：传感器任务(假数据) -> 消息队列 -> 上报任务
  *
  *  数据流向（老师要的"消息队列"就用在这）：
  *    sensor_task (100ms 生产) --osMessageQueue--> report_task (5s 消费/打印)
  *    阶段2 会把消费端换成 MQTT 上报，采集端换成真实传感器，接口不变。
  */
#ifndef __APP_SENSOR_H
#define __APP_SENSOR_H

#include "main.h"
#include "cmsis_os.h"

/* 一条传感器消息（队列里传的就是这个结构体） */
typedef struct
{
    uint32_t seq;        /* 序号，演示用 */
    int32_t  temp_x10;   /* 温度 x10，如 253 = 25.3'C（避免 microLIB 打印浮点的坑） */
    int32_t  hum_x10;    /* 湿度 x10，如 601 = 60.1% */
} sensor_msg_t;

extern osMessageQueueId_t sensor_queue;   /* 阶段2 MQTT 上报任务也要从这取数据 */

/* 创建队列 + sensor_task + report_task，在 MX_FREERTOS_Init 里调用 */
void app_sensor_init(void);

/* 取最新一条传感器数据（互斥锁保护，跨任务安全）
   返回 1=有效数据  0=还没有任何数据 */
int app_sensor_get_latest(sensor_msg_t *out);

#endif /* __APP_SENSOR_H */
