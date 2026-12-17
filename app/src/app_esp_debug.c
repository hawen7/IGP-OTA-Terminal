/**
  * @file    app_esp_debug.c
  * @brief   AT 自检 + 手动调试模式 —— 从 main.c 原样搬迁
  */
#include "app_esp_debug.h"
#include "app_config.h"
#include "bsp_esp8266.h"
#include <stdio.h>
#include <string.h>

volatile uint8_t  esp_manual_mode = 0;      /* 1=把电脑敲的字符原样转发给 ESP */

/* 手动模式的发送队列：中断里只入队，主循环再发给 ESP（中断里不能阻塞发送，否则丢字符） */
#define MAN_TX_BUF_SIZE   128
volatile uint8_t  man_tx_buf[MAN_TX_BUF_SIZE];
volatile uint16_t man_tx_head = 0;
volatile uint16_t man_tx_tail = 0;

/* 中断里只入队，真正发送交给 ESP8266_ManualForward()（主循环） */
void app_esp_debug_on_rx(uint8_t b)
{
	uint16_t next;

	if (!esp_manual_mode) return;
	next = (uint16_t)((man_tx_head + 1) % MAN_TX_BUF_SIZE);
	if (next != man_tx_tail) {
		man_tx_buf[man_tx_head] = b;
		man_tx_head = next;
	}
}

/* 把队列里的字符逐字节发给 ESP。只等 TXE（几个 us），不等 TC，避免拖慢主循环 */
static void ESP8266_ManualForward(void)
{
	while (man_tx_tail != man_tx_head)
	{
		uint8_t ch = man_tx_buf[man_tx_tail];
		man_tx_tail = (uint16_t)((man_tx_tail + 1) % MAN_TX_BUF_SIZE);
		while ((esp_huart.Instance->SR & USART_SR_TXE) == 0) { }
		esp_huart.Instance->DR = ch;
	}
}

/* 手动调试模式：电脑敲什么就转发给 ESP，ESP 回什么就打印什么 */
void ESP8266_ManualMode(void)
{
	printf("\r\n===== MANUAL MODE =====\r\n");
	printf("Type AT commands in the serial tool (USART1, 115200).\r\n");
	printf("Remember to tick 'send with new line' so that \\r\\n is appended.\r\n");
	printf("e.g.  AT    AT+GMR    AT+CIFSR    AT+CWLAP\r\n");
	printf("Module reply is printed raw below:\r\n\r\n");
	man_tx_head = 0;
	man_tx_tail = 0;
	esp_manual_mode = 1;
	while (1)
	{
		ESP8266_ManualForward();        /* 先把电脑敲的字符送出去 */
		ESP8266_PollRx();               /* v3: DMA 环 -> esp_rx_buf */
		if (esp_rx_len > 0)
		{
			printf("%s", esp_rx_buf);
			ESP8266_ClearRx();
		}
		HAL_Delay(5);
	}
}

/* ESP8266 测试总入口（进去就不回来了） */
void ESP8266_Test_Run(void)
{
	uint32_t baud;
	char cmd[160];

	printf("\r\n\r\n========== ESP8266 TEST START ==========\r\n");
	printf("J8 socket: USART3  PB10(TX) -> URXD,  PB11(RX) <- UTXD\r\n");
	printf("PF6 = CH_PD (high),  PF7 = RST (high)\r\n");
	printf("USART1: debug output to PC\r\n");

	ESP8266_PortInit();
	ESP8266_HardReset();
	ESP8266_Init();

	printf("\r\n--- STEP 1 : auto detect baudrate ---\r\n");
	baud = ESP8266_AutoBaud();
	if (baud == 0)
	{
		printf("\r\n>>> USART3 gets no reply on any baudrate. Check:\r\n");
		printf("    1. Only ONE module plugged: J8(ESP8266) and J9(HC-05) share the same UART!\r\n");
		printf("    2. Module inserted the right way round (do not force it)\r\n");
		printf("    3. 3.3V rail must be strong (ESP peak 300mA), use an adapter not a weak USB port\r\n");
		printf("    4. Module may not have AT firmware -> reflash ESP8266 AT firmware\r\n");
		printf("    5. Last resort: wire the module to a USB-TTL (CH340) and send AT from PC\r\n");
		return;
	}
	printf(">>> baudrate = %lu\r\n", (unsigned long)baud);

	printf("\r\n--- STEP 2 : basic AT commands ---\r\n");
	ESP8266_RunCmd("echo off", "ATE0", "OK", 1000);
	ESP8266_RunCmd("fw version", "AT+GMR", "OK", 2000);
	ESP8266_RunCmd("software reset", "AT+RST", "OK", 3000);
	printf("   waiting for reboot ...\r\n");
	HAL_Delay(2500);
	ESP8266_ClearRx();
	ESP8266_RunCmd("station mode", "AT+CWMODE=1", "OK", 2000);
	ESP8266_RunCmd("local ip", "AT+CIFSR", "OK", 2000);

	printf("\r\n--- STEP 3 : scan WiFi (up to 15s) ---\r\n");
	ESP8266_RunCmd("scan ap", "AT+CWLAP", "OK", 15000);

	/* 扫描结果里有没有你填的那个热点？这一步能提前区分"密码错"和"根本搜不到" */
	if (strlen(ESP_WIFI_SSID) > 0)
	{
		if (strstr(esp_rx_buf, ESP_WIFI_SSID) != NULL)
			printf("   -> \"%s\" IS visible in the 2.4G scan, good\r\n", ESP_WIFI_SSID);
		else
			printf("   -> \"%s\" NOT visible: 5G only / hidden / too far / 802.11ax only\r\n", ESP_WIFI_SSID);
	}

	if (strlen(ESP_WIFI_SSID) > 0)
	{
		printf("\r\n--- STEP 4 : join WiFi ---\r\n");
		snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", ESP_WIFI_SSID, ESP_WIFI_PWD);
		if (ESP8266_RunCmd("join ap", cmd, "OK", 25000) == 1)
		{
			ESP8266_RunCmd("ip again", "AT+CIFSR", "OK", 3000);

			printf("\r\n--- STEP 5 : TCP ---\r\n");
			ESP8266_RunCmd("single link", "AT+CIPMUX=0", "OK", 2000);
			snprintf(cmd, sizeof(cmd), "AT+CIPSTART=\"TCP\",\"%s\",%d", ESP_TCP_HOST, ESP_TCP_PORT);
			if (ESP8266_RunCmd("tcp connect", cmd, "OK", 10000) == 1)
			{
				/* "GET / HTTP/1.1\r\n\r\n" 正好 18 个字节 */
				const char *req = "GET / HTTP/1.1\r\n\r\n";
				ESP8266_ClearRx();
				printf("\r\n[HTTP GET] send : AT+CIPSEND=18\r\n");
				ESP8266_Send("AT+CIPSEND=18");
				if (ESP8266_WaitKeyword(">", 3000) == 1)
				{
					HAL_UART_Transmit(&esp_huart, (uint8_t *)req, 18, ESP_TX_TIMEOUT);
					if (ESP8266_WaitKeyword("SEND OK", 6000) == 1)
						printf("   -> TCP data sent OK, ESP8266 works fine!\r\n");
					else
						printf("   -> data NOT sent (SEND FAIL or timeout)\r\n");
					ESP8266_RunCmd("tcp close", "AT+CIPCLOSE", "OK", 3000);
				}
				else
				{
					printf("   -> no '>' prompt, CIPSEND refused\r\n");
				}
			}
		}
		else
		{
			printf("   -> cannot join AP: check SSID/PWD, ESP8266 supports 2.4G only\r\n");
		}
	}
	else
	{
		printf("\r\n--- STEP 4 : skip WiFi test (ESP_WIFI_SSID empty) ---\r\n");
	}

	printf("\r\n========== AUTO TEST DONE, ENTER MANUAL MODE ==========\r\n");
	ESP8266_ManualMode();
}
