/**
  * @file    app_web.c
  * @brief   本地网页服务器 —— 从 main.c 搬迁，只做了两件事：
  *          1) 函数名 ESP8266_HttpServer_Run -> app_web_run
  *          2) LED 直写 GPIO 改为调用 app_led_set()/app_led_get()（行为不变）
  *          注意：所有字符串常量必须是纯 ASCII（Keil AC5 按 GBK 解析，中文会吃掉引号）
  */
#include "app_web.h"
#include "app_led.h"
#include "app_config.h"
#include "app_ota.h"
#include "app_mqtt.h"
#include "bsp_esp8266.h"
#include "bsp_uart_debug.h"   /* app_printf 原型（printf 宏指向它） */
#include "cmsis_os.h"   /* osDelay：RTOS 下主循环必须让出 CPU */
#include <stdio.h>
#include <string.h>

/* 多任务环境：printf 走整句加锁版本，防止输出穿插 */
#define printf app_printf

/* ==========================================================================
 *  本地网页服务器：模块开 AP 热点 + 8080 端口，手机浏览器访问 192.168.4.1:8080
 *  注意：所有字符串常量必须是纯 ASCII（Keil AC5 按 GBK 解析，中文会吃掉引号）
 * ========================================================================== */
static const char HTTP_PAGE[] =
	"HTTP/1.1 200 OK\r\n"
	"Content-Type: text/html; charset=utf-8\r\n"
	"Connection: close\r\n"
	"Cache-Control: no-store\r\n"
	"\r\n"
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
	"<title>STM32 Web Server</title>"
	"<style>"
	"body{font-family:Arial,Helvetica,sans-serif;text-align:center;margin-top:48px;background:#f5f7fa}"
	"h2{color:#1f2d3d}p{color:#4a5568;font-size:18px}"
	"a{display:inline-block;padding:14px 30px;margin:10px;background:#2d7ef7;color:#fff;"
	"text-decoration:none;border-radius:10px;font-size:20px}"
	"a.gray{background:#8a94a6}"
	"</style></head><body>"
	"<h2>STM32F407 + ESP8266</h2>"
	"<p>Web server is running.</p>"
	"<p>LED1 is <b>%s</b></p>"
	"<a href=\"/on\">LED ON</a><a class=\"gray\" href=\"/off\">LED OFF</a>"
	"</body></html>";

static char http_body[900];

/* 给指定链接回一个完整的 HTTP 响应 */
static void ESP8266_HttpReply(int link_id, const char *led_state)
{
	char cmd[48];
	int  len;

	len = snprintf(http_body, sizeof(http_body), HTTP_PAGE, led_state);
	snprintf(cmd, sizeof(cmd), "AT+CIPSEND=%d,%d", link_id, len);
	printf("[reply] %s  (%d bytes)\r\n", cmd, len);

	ESP8266_ClearRx();
	ESP8266_Send(cmd);
	if (ESP8266_WaitKeyword(">", 2000) != 1)
	{
		printf("   -> no '>' prompt, give up this request\r\n");
		return;
	}
	HAL_UART_Transmit(&esp_huart, (uint8_t *)http_body, (uint16_t)len, 3000);
	if (ESP8266_WaitKeyword("SEND OK", 5000) == 1) printf("   -> page sent OK\r\n");
	else                                           printf("   -> SEND FAIL / timeout\r\n");

	snprintf(cmd, sizeof(cmd), "AT+CIPCLOSE=%d", link_id);
	ESP8266_RunCmd("close link", cmd, "OK", 2000);
}

/* 处理一包数据：从 +IPD,<id>,<len>: 后面找 HTTP 请求 */
static void ESP8266_HttpHandle(const char *s)
{
	const char *p, *q, *colon;
	int link_id = 0;

	printf("%s", s);                        /* 原始内容照打，没有手机时也能看到请求 */

	p = strstr(s, "+IPD,");
	if (p == NULL) return;
	q = p + 5;

	while (*q >= '0' && *q <= '9') { link_id = link_id * 10 + (*q - '0'); q++; }  /* 链接号 */
	if (*q == ',')
	{
		q++;
		while (*q >= '0' && *q <= '9') { q++; }                                   /* 跳过长度 */
	}
	colon = strchr(q, ':');
	if (colon == NULL) return;
	q = colon + 1;

	if (strstr(q, "GET /on") != NULL)
	{
		app_led_set(1);;   /* 低电平点亮 */
		ESP8266_HttpReply(link_id, "ON");
	}
	else if (strstr(q, "GET /off") != NULL)
	{
		app_led_set(0);;
		ESP8266_HttpReply(link_id, "OFF");
	}
	else
	{
		ESP8266_HttpReply(link_id,
			app_led_get() ? "ON" : "OFF");
	}
}

/* 网页服务器总入口（进去就不回来了） */
void app_web_run(void)
{
	static char in[ESP_RX_BUF_SIZE];
	char cmd[96];
#if AUTO_START_MQTT
	uint32_t last_mqtt_try = 0;
	uint8_t  mqtt_first_try = 1;    /* 1 = 开机立即发起第一次上云（不再干等 20s） */
#endif

	printf("\r\n\r\n========== LOCAL WEB SERVER ==========\r\n");
	printf("AP  : %s   pwd: %s\r\n", HTTP_AP_SSID, HTTP_AP_PWD);
	printf("URL : http://192.168.4.1:%d\r\n\r\n", HTTP_AP_PORT);

	ESP8266_PortInit();          /* PF6/PF7 拉高（USART3 由 CubeMX 的 MX_USART3_UART_Init 初始化） */
	ESP8266_HardReset();         /* 硬复位模块，等它启动 */
	ESP8266_Init();              /* 开接收中断 */

	ESP8266_RunCmd("echo off",  "ATE0", "OK", 1000);
	ESP8266_RunCmd("ap mode",   "AT+CWMODE=2", "OK", 2000);
	snprintf(cmd, sizeof(cmd), "AT+CWSAP=\"%s\",\"%s\",5,3", HTTP_AP_SSID, HTTP_AP_PWD);
	ESP8266_RunCmd("set ap", cmd, "OK", 5000);
	ESP8266_RunCmd("ap ip",     "AT+CIFSR", "OK", 2000);
	ESP8266_RunCmd("multi link","AT+CIPMUX=1", "OK", 2000);
	snprintf(cmd, sizeof(cmd), "AT+CIPSERVER=1,%d", HTTP_AP_PORT);
	if (ESP8266_RunCmd("tcp server", cmd, "OK", 3000) != 1)
	{
		printf("\r\n>>> CIPSERVER failed. AT+CIPMUX=1 must come first,\r\n");
		printf("    and the module only accepts one server - restart the board and retry.\r\n");
		return;
	}
	esp_ap_server_open = 1;     /* 服务器已开，后续 MQTT/OTA 只需关一次 */

	printf("\r\n>>> READY.\r\n");
	printf("    phone  : join WiFi \"%s\"  pwd %s\r\n", HTTP_AP_SSID, HTTP_AP_PWD);
	printf("    browser: http://192.168.4.1:%d\r\n", HTTP_AP_PORT);

	while (1)
	{
#if AUTO_START_MQTT
		/* 开机自动上云：不再等串口发 "MQTT"；没连上（热点没开等）就周期重试。
		 * 上云成功后模块切 STA 模式，本地 AP 网页服务器随之让位（模块只有一个射频） */
		if (!app_mqtt_is_active() &&
		    (mqtt_first_try ||
		     HAL_GetTick() - last_mqtt_try >= MQTT_RETRY_MS))
		{
			mqtt_first_try = 0;
			last_mqtt_try = HAL_GetTick();
			printf("\r\n[auto] bringing MQTT online ...\r\n");
			app_mqtt_autostart();
		}
#endif
		ESP8266_PollRx();             /* v3: DMA 环 -> esp_rx_buf */
		if (esp_rx_len > 0)
		{
			uint16_t n;
			/* 先取走再打印：否则打印期间新到的数据会被下一句清掉 */
			__disable_irq();
			n = esp_rx_len;
			if (n > ESP_RX_BUF_SIZE - 1) n = ESP_RX_BUF_SIZE - 1;
			memcpy(in, esp_rx_buf, n);
			in[n] = '\0';
			esp_rx_len = 0;
			esp_rx_buf[0] = '\0';
			__enable_irq();

			ESP8266_HttpHandle(in);
		}
		app_ota_poll();               /* OTA 阶段3：串口升级命令处理 */
		app_mqtt_poll();              /* OneNET：串口 "MQTT" 命令处理 */
		osDelay(5);                   /* RTOS：让出 CPU 给 sensor/report 等任务 */
	}
}
