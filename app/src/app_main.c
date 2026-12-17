/**
  * @file    app_main.c
  * @brief   业务层总入口 + 全局中断分发器（全工程只此一份 HAL 回调）
  */
#include "app_main.h"
#include "app_config.h"
#include "app_web.h"
#include "app_esp_debug.h"
#include "app_ota.h"
#include "app_mqtt.h"
#include "app_gui.h"
#include "bsp_uart_debug.h"
#include "bsp_esp8266.h"
#include "usart.h"    /* huart1 */
#include "cmsis_os.h"
#include <stdio.h>

void app_init(void)
{
	/* OTA: App 被链接到 0x08008000（Bootloader 在 0x08000000），
	   必须把中断向量表指到 App 区，否则一进中断就跑飞 */
	SCB->VTOR = 0x08008000UL;

	HAL_UART_Receive_IT(&huart1, &rx_data, 1);
	printf("System Ready! Waiting for file...\r\n");

	/* 注意：原来这里直接调 app_web_run()（死循环）——FreeRTOS 下会卡死调度器。
	   业务主循环已搬进 main_task，由 app_rtos_init() 创建（freertos.c 里调用） */
}

/* ==================== FreeRTOS 任务 ==================== */

/* 业务主任务：跑原来的 app_web_run 主循环（ESP8266 + 自动上云 + OTA 轮询） */
static void main_task_entry(void *argument)
{
	(void)argument;

#if ESP8266_TEST_ENABLE
#if ESP_MODE_WEB_SERVER
	app_web_run();                 /* 本地网页：手机连 AP，访问 192.168.4.1:8080 */
#else
	ESP8266_Test_Run();            /* AT 指令自动测试 + 手动调试 */
#endif
#endif

	/* 正常情况下永远到不了这里；万一上面 return 了也别让任务退出 */
	for (;;)
	{
		osDelay(1000);
	}
}

static osThreadId_t main_task_handle;
static const osThreadAttr_t main_task_attr = {
	.name = "mainTask", .stack_size = 4096,     /* printf 链最深约 1.2KB，给 4KB 稳妥 */
	.priority = (osPriority_t) osPriorityNormal,
};

/* 在 MX_FREERTOS_Init 里调用：创建业务主任务 */
void app_rtos_init(void)
{
	debug_print_lock_create();   /* 先建 printf 锁：多任务并发打印不打架 */

	app_ota_task_create();       /* 阶段3B：事件组 + OTA 独立任务（平时睡，等 MQTT 放行） */
	app_gui_init();              /* 阶段4：LVGL 界面任务（第 5 个任务） */

	main_task_handle = osThreadNew(main_task_entry, NULL, &main_task_attr);
	if (main_task_handle == NULL)
	{
		printf("[main] task create FAILED! (heap full?)\r\n");
	}
	else
	{
		printf("[main] task created ok\r\n");
	}
}

void app_loop(void)
{
	/* 非 RTOS 模式的历史遗留入口，当前业务全部跑在 FreeRTOS 任务里；
	 * main.c 的兜底 while(1) 会调它，保持空实现防止调度器异常返回时跑飞 */
}

/* ==================== 中断分发：全工程只能有这一份 HAL 回调 ==================== */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
	if (huart->Instance == USART3)
	{
		ESP8266_OnRxIsr();             /* 模块自己管缓冲和重新开接收 */
		return;
	}

	if (huart->Instance == USART1)
	{
		app_esp_debug_on_rx(rx_data);  /* 手动调试模式：字符入队 */
		app_ota_on_rx(rx_data);        /* OTA 阶段3：串口收固件 -> W25Q128 */
		app_mqtt_on_rx(rx_data);       /* OneNET：匹配 "MQTT" 命令 */

		__HAL_UART_CLEAR_OREFLAG(huart);
		HAL_UART_Receive_IT(&huart1, &rx_data, 1);
	}
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
	if (huart->Instance == USART3)
	{
		ESP8266_OnError();
	}
}
