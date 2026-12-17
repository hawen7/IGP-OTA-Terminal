/**
  * @file    bsp_uart_debug.c
  * @brief   printf 重定向到 USART1（代码与原 main.c 一致）
  *  RTOS 改造：多任务同时 printf 会互相穿插（microLIB printf 非线程安全）。
  *  提供 app_printf()：整句加锁，多任务打印不再串行错位。
  *  需要跨任务打印的文件里 #define printf app_printf 即可。
  */
#include "bsp_uart_debug.h"
#include "usart.h"    /* huart1 */
#include "cmsis_os.h"
#include <stdio.h>
#include <stdarg.h>

uint8_t rx_data;

static osMutexId_t s_print_lock = NULL;

/* 在创建任务之前调用（app_rtos_init 开头）：此时单上下文，建锁无竞争 */
void debug_print_lock_create(void)
{
	if (s_print_lock == NULL)
	{
		s_print_lock = osMutexNew(NULL);
	}
}

/* 整句加锁的 printf：多任务调用输出不会互相穿插。
   内核启动前的打印（单上下文）自动跳过加锁 */
void app_printf(const char *fmt, ...)
{
	va_list ap;
	int locked = (s_print_lock != NULL &&
	              osKernelGetState() == osKernelRunning);

	if (locked) osMutexAcquire(s_print_lock, osWaitForever);

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);

	if (locked) osMutexRelease(s_print_lock);
}

/* 标准重定向入口：不加锁（整句锁在 app_printf 里做，这里锁会死锁） */
int fputc(int ch, FILE *f)
{
	HAL_UART_Transmit(&huart1, (uint8_t *)&ch, 1, 0xFFFF);
	return ch;
}
