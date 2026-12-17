/**
  * @file    app_sensor.c
  * @brief   FreeRTOS 阶段1：假温湿度采集 -> 消息队列 -> 周期上报
  *
  *  sensor_task  : 每 100ms 生成一条假温湿度（随机游走），塞进消息队列；
  *                 队列满时丢弃最旧一条再放（保证新数据优先，模拟真实采集）。
  *  report_task  : 每 5 秒从队列取数据（取到最新一条），串口打印。
  *                 阶段2 把打印换成 MQTT 上报，任务结构不动。
  */
#include "app_sensor.h"
#include "app_config.h"
#include "bsp_uart_debug.h"     /* app_printf 声明在这里 */
#include <stdio.h>
#include <stdlib.h>
#if DHT11_ENABLE
#include "bsp_dht11.h"
#endif

/* 多任务环境：printf 走整句加锁版本，防止输出穿插 */
#define printf app_printf

#define SENSOR_PERIOD_MS    2000    /* 采集周期：DHT11 采样率 1Hz，取 2s */
#define REPORT_PERIOD_MS    5000    /* 上报周期 */
#define SENSOR_QUEUE_LEN    10      /* 队列深度：10 条消息 */

osMessageQueueId_t sensor_queue = NULL;

/* 最新值缓存：report_task（队列消费端）写入，MQTT 上报任务读取 */
static sensor_msg_t s_latest;
static int          s_have_data = 0;
static osMutexId_t  s_latest_lock = NULL;

static osThreadId_t sensor_task_handle;
static osThreadId_t report_task_handle;

static const osThreadAttr_t sensor_attr = {
    .name = "sensorTask", .stack_size = 1024,
    .priority = (osPriority_t) osPriorityNormal,
};
static const osThreadAttr_t report_attr = {
    .name = "reportTask", .stack_size = 1536,
    .priority = (osPriority_t) osPriorityNormal,
};

/* ---------------- 生产者：传感器采集任务 ---------------- */
static void sensor_task(void *argument)
{
    sensor_msg_t m;
    uint32_t seq = 0;
    int32_t temp = 250, hum = 600;   /* 当前值（x10），上报与打印都用它 */

    (void)argument;
#if DHT11_ENABLE
    printf("[sensor] task start, period %d ms (DHT11 @PG9)\r\n", SENSOR_PERIOD_MS);
#else
    printf("[sensor] task start, period %d ms (SIMULATED data, DHT11 off)\r\n", SENSOR_PERIOD_MS);
#endif

    for (;;)
    {
#if DHT11_ENABLE
        /* 真实传感器：失败（超时/校验错）沿用旧值，上报不中断 */
        int32_t t, h;
        int rc = DHT11_Read(&t, &h);
        if (rc == 0)
        {
            temp = t;
            hum  = h;
        }
        else
        {
            /* 失败细分：-11=无应答(多半没插好) -1x=时序中断 -20=校验和错 */
            printf("[dht11] read failed rc=%d, keep last (%d.%d'C %d.%d%%)\r\n",
                   (int)rc,
                   (int)(temp / 10), (int)(temp % 10),
                   (int)(hum / 10),  (int)(hum % 10));
        }
#else
        /* 模拟数据：围绕基准值随机游走（链路演示/答辩用，接口与真实传感器一致） */
        temp += rand() % 21 - 10;                    /* ±1.0'C */
        if (temp > 300) temp = 300;
        if (temp < 200) temp = 200;

        hum += rand() % 21 - 10;                     /* ±1.0% */
        if (hum > 700) hum = 700;
        if (hum < 500) hum = 500;
#endif

        m.seq      = ++seq;
        m.temp_x10 = temp;
        m.hum_x10  = hum;

        /* 队列满：先丢最旧一条，再放新的（采集端永不阻塞） */
        if (osMessageQueuePut(sensor_queue, &m, 0, 0) != osOK)
        {
            sensor_msg_t drop;
            osMessageQueueGet(sensor_queue, &drop, NULL, 0);
            osMessageQueuePut(sensor_queue, &m, 0, 0);
        }

        osDelay(SENSOR_PERIOD_MS);
    }
}

/* ---------------- 消费者：上报任务 ---------------- */
static void report_task(void *argument)
{
    sensor_msg_t m, latest;
    (void)argument;

    printf("[report] task start, period %d ms\r\n", REPORT_PERIOD_MS);

    for (;;)
    {
        osDelay(REPORT_PERIOD_MS);   /* 固定周期：每 5 秒上报一次 */

        /* 排空队列，只留最新一条（上报要的是当前值，不是 5 秒攒下的历史） */
        if (osMessageQueueGet(sensor_queue, &latest, NULL, 0) != osOK)
        {
            continue;                /* 队列空（采集任务没跑起来），跳过本次 */
        }
        while (osMessageQueueGet(sensor_queue, &m, NULL, 0) == osOK)
        {
            latest = m;
        }

        printf("[report] seq=%lu  temp=%d.%d'C  hum=%d.%d%%\r\n",
               (unsigned long)latest.seq,
               (int)(latest.temp_x10 / 10), (int)(latest.temp_x10 % 10),
               (int)(latest.hum_x10 / 10),  (int)(latest.hum_x10 % 10));

        /* 存入最新值缓存，供 MQTT 上报任务取用 */
        osMutexAcquire(s_latest_lock, osWaitForever);
        s_latest    = latest;
        s_have_data = 1;
        osMutexRelease(s_latest_lock);
    }
}

/* ---------------- 对外接口：取最新一条传感器数据 ---------------- */
int app_sensor_get_latest(sensor_msg_t *out)
{
    int have;
    if (out == NULL || s_latest_lock == NULL) return 0;

    osMutexAcquire(s_latest_lock, osWaitForever);
    *out = s_latest;
    have = s_have_data;
    osMutexRelease(s_latest_lock);
    return have;
}

/* ---------------- 初始化：建队列 + 建任务 ---------------- */
void app_sensor_init(void)
{
#if DHT11_ENABLE
    DHT11_Init();    /* DHT11 引脚 + DWT 微秒计时（须在任务开跑前做好） */
#endif

    sensor_queue = osMessageQueueNew(SENSOR_QUEUE_LEN, sizeof(sensor_msg_t), NULL);
    if (sensor_queue == NULL)
    {
        printf("[sensor] queue create FAILED\r\n");
        return;
    }

    s_latest_lock = osMutexNew(NULL);    /* 最新值缓存的保护锁 */

    sensor_task_handle = osThreadNew(sensor_task, NULL, &sensor_attr);
    report_task_handle = osThreadNew(report_task, NULL, &report_attr);
    (void)sensor_task_handle;
    (void)report_task_handle;

    printf("[sensor] queue(%d x %u B) + 2 tasks created\r\n",
           SENSOR_QUEUE_LEN, (unsigned)sizeof(sensor_msg_t));
}
