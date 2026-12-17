/**
  * @file    bsp_uart_debug.h
  * @brief   USART1 调试口：printf 重定向 + 接收字节
  */
#ifndef __BSP_UART_DEBUG_H
#define __BSP_UART_DEBUG_H

#include "main.h"

/* USART1 中断收到的最后一个字节（名字沿用原来 main.c 里的 rx_data） */
extern uint8_t rx_data;

/* 创建 printf 互斥锁：必须在创建任务之前调用（app_rtos_init 开头） */
void debug_print_lock_create(void);

/* 整句加锁的 printf：跨任务打印用它，避免两个任务的输出互相穿插。
   用法：在文件 #include 之后加  #define printf app_printf  */
void app_printf(const char *fmt, ...);

#endif /* __BSP_UART_DEBUG_H */
