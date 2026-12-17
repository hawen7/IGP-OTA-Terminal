/**
  * @file    bsp_esp8266.c
  * @brief   ESP-01S 驱动（USART3）—— v2 双链路版
  *          - USART3 本体改由 CubeMX 初始化（IGP.ioc 已加 USART3，生成 MX_USART3_UART_Init + huart3）
  *          - 本文件只管 PF6(CH_PD)/PF7(RST) 电源时序、收发、缓冲和 AT 收发原语
  *          - USART3_IRQHandler 由 CubeMX 生成在 stm32f4xx_it.c（这里不再重复定义）
  *          - 新增下行数据保全（Stash/TakeStash），修掉"发送前 ClearRx 擦掉刚到命令"的丢包 bug
  */
#include "bsp_esp8266.h"
#include <stdio.h>
#include <string.h>

volatile uint8_t  esp_rx_byte;              /* v3 DMA 后不再使用，保留符号 */
/* esp_rx_buf 是纯 CPU 读写的大缓冲，放 CCM（主 SRAM 给 DMA 环让位） */
char              esp_rx_buf[ESP_RX_BUF_SIZE] __attribute__((section(".ccmram"), zero_init));
volatile uint16_t esp_rx_len = 0;
volatile uint8_t  esp_rx_overflow = 0;

/* AP 网页服务器的 TCP 服务状态：1=开着 0=已关。
   CIPSERVER=0 对未开启的服务器会回 ERROR，调用方据此跳过重复关闭。 */
volatile uint8_t  esp_ap_server_open = 0;

/* 下行数据保全缓冲：发送 AT 指令前把已收到还没处理的数据搬进来 */
#define ESP_STASH_SIZE   512
static char     s_stash[ESP_STASH_SIZE];
static uint16_t s_stash_len = 0;

/* v3 起 USART3 RX 改为 DMA 循环缓冲搬运（见文件尾），不再走逐字节中断。
 * 保留空函数：app_main.c 的 HAL_UART_RxCpltCallback 分发还在引用它，
 * 改 DMA 后 RXNE 中断不会再触发，此函数实际不会再被调用 */
void ESP8266_OnRxIsr(void)
{
}

/* 打开 PF6/PF7：CH_PD 和 RST 必须为高，模块才工作（原理图：PF6=CH_PD, PF7=RST）
 * USART3 本体由 CubeMX 的 MX_USART3_UART_Init() 初始化（main() 里会先调到） */
void ESP8266_PortInit(void)
{
	GPIO_InitTypeDef gi = {0};

	/* v3 DMA 接收后不再依赖逐字节中断的实时性（ISR 延迟 >21.7us 就丢字节的
	 * 问题从根上消失），NVIC 保留使能只是为了出错时中断能进来，无害 */
	HAL_NVIC_SetPriority(USART3_IRQn, 1, 0);
	HAL_NVIC_EnableIRQ(USART3_IRQn);

	__HAL_RCC_GPIOF_CLK_ENABLE();
	HAL_GPIO_WritePin(ESP_CHPD_Port, ESP_CHPD_Pin, GPIO_PIN_SET);
	HAL_GPIO_WritePin(ESP_RST_Port,  ESP_RST_Pin,  GPIO_PIN_SET);
	gi.Pin   = ESP_CHPD_Pin | ESP_RST_Pin;
	gi.Mode  = GPIO_MODE_OUTPUT_PP;
	gi.Pull  = GPIO_NOPULL;
	gi.Speed = GPIO_SPEED_FREQ_LOW;
	HAL_GPIO_Init(GPIOF, &gi);
}

/* 硬复位模块：RST 拉低 50ms 再放开，等它重启完 */
void ESP8266_HardReset(void)
{
	HAL_GPIO_WritePin(ESP_RST_Port, ESP_RST_Pin, GPIO_PIN_RESET);
	HAL_Delay(50);
	HAL_GPIO_WritePin(ESP_CHPD_Port, ESP_CHPD_Pin, GPIO_PIN_SET);
	HAL_GPIO_WritePin(ESP_RST_Port,  ESP_RST_Pin,  GPIO_PIN_SET);
	HAL_Delay(800);
}

#define ESP_DMA_RING_SIZE  16384UL
static uint8_t              s_dma_ring[ESP_DMA_RING_SIZE];
static DMA_HandleTypeDef    s_hdma_rx;
static volatile uint16_t    s_dma_rd = 0;       /* CPU 已读到的位置 */
static volatile uint8_t     s_dma_ready = 0;

/* 清空 ESP 接收缓冲区（会丢数据！发送前要保全请用 ESP8266_StashRx）
 * v3：DMA 环里已收到还没排水的字节也一并丢弃（读指针直接追平写指针） */
void ESP8266_ClearRx(void)
{
	if (s_dma_ready)
		s_dma_rd = (uint16_t)(ESP_DMA_RING_SIZE - __HAL_DMA_GET_COUNTER(&s_hdma_rx));
	esp_rx_len = 0;
	esp_rx_overflow = 0;
	esp_rx_buf[0] = '\0';
}

/* 保全：把当前接收缓冲里的数据搬进 stash，再清空接收缓冲（中断安全）。
 * 用在每次 AT 发送前，保证"已到但还没处理"的云端命令不被擦掉 */
void ESP8266_StashRx(void)
{
	uint16_t n;

	ESP8266_PollRx();            /* 先把 DMA 环里的新字节排进 esp_rx_buf 再保全 */
	__disable_irq();
	n = esp_rx_len;
	if (n > ESP_RX_BUF_SIZE - 1) n = ESP_RX_BUF_SIZE - 1;
	if (n > 0)
	{
		if (n > ESP_STASH_SIZE - s_stash_len - 1)
			n = (uint16_t)(ESP_STASH_SIZE - s_stash_len - 1);
		if (n > 0)
		{
			memcpy(&s_stash[s_stash_len], esp_rx_buf, n);
			s_stash_len += n;
			s_stash[s_stash_len] = '\0';
		}
	}
	esp_rx_len      = 0;
	esp_rx_overflow = 0;
	esp_rx_buf[0]   = '\0';
	__enable_irq();
}

/* 取走保全的数据（读完自动清空），返回字节数 0=无 */
uint16_t ESP8266_TakeStash(char *out, uint16_t max)
{
	uint16_t n;

	__disable_irq();
	n = s_stash_len;
	if (n > max - 1) n = (uint16_t)(max - 1);
	memcpy(out, s_stash, n);
	out[n] = '\0';
	s_stash_len = 0;
	__enable_irq();
	return n;
}

/* ==================== v3 核心：USART3 RX 循环 DMA ====================
 * 为什么必须 DMA：460800 波特率 = 46KB/s，字节间隔 21.7us。逐字节中断
 * 方案里，任何一次 >21.7us 的关中断窗口（W25Q 落盘、DHT11 位读取、
 * GUI 刷屏……）都会造成 ORE 溢出丢字节。丢 1 个字节 -> +IPD 解析错位 ->
 * 整段 ~1460B 丢失，实测 OTA 287KB 每次丢 3~4 段，永远卡在 98%。
 * DMA 循环模式由硬件搬运字节，完全不经过 CPU，永不溢出：
 *   RX 数据 -> DMA1_Stream1(Ch4) -> 16KB 环形缓冲
 * CPU 侧调 ESP8266_PollRx() 把环里新字节追加进 esp_rx_buf（原接口不变，
 * WaitKeyword/StashRx/OTA 下载循环都在周期性调用）。
 * 两级缓冲容忍度：DMA 环 16KB(350ms) + esp_rx_buf 8KB(175ms) ≈ 0.5 秒，
 * 足够扛住任何一次 W25Q 落盘阻塞。（变量定义在文件头，函数在这里） */

static void ESP8266_DmaRxStart(void)
{
	if (s_dma_ready) return;

	__HAL_RCC_DMA1_CLK_ENABLE();
	s_hdma_rx.Instance                 = DMA1_Stream1;          /* F407: USART3_RX = DMA1/S1/Ch4 */
	s_hdma_rx.Init.Channel             = DMA_CHANNEL_4;
	s_hdma_rx.Init.Direction           = DMA_PERIPH_TO_MEMORY;
	s_hdma_rx.Init.PeriphInc           = DMA_PINC_DISABLE;
	s_hdma_rx.Init.MemInc              = DMA_MINC_ENABLE;
	s_hdma_rx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
	s_hdma_rx.Init.MemDataAlignment    = DMA_MDATAALIGN_BYTE;
	s_hdma_rx.Init.Mode                = DMA_CIRCULAR;
	s_hdma_rx.Init.Priority            = DMA_PRIORITY_HIGH;
	s_hdma_rx.Init.FIFOMode            = DMA_FIFOMODE_DISABLE;
	HAL_DMA_Init(&s_hdma_rx);
	__HAL_LINKDMA(&esp_huart, hdmarx, s_hdma_rx);

	s_dma_rd = 0;
	HAL_DMA_Start(&s_hdma_rx, (uint32_t)&USART3->DR, (uint32_t)s_dma_ring, ESP_DMA_RING_SIZE);
	SET_BIT(USART3->CR3, USART_CR3_DMAR);       /* USART3 RX 交给 DMA */
	s_dma_ready = 1;
}

static void ESP8266_DmaRxStop(void)
{
	if (!s_dma_ready) return;
	CLEAR_BIT(USART3->CR3, USART_CR3_DMAR);
	HAL_DMA_Abort(&s_hdma_rx);
	s_dma_ready = 0;
}

/* 把 DMA 环里新到的字节排进 esp_rx_buf（所有读 esp_rx_buf 的地方都要周期调） */
void ESP8266_PollRx(void)
{
	uint16_t wr;

	if (!s_dma_ready) return;
	wr = (uint16_t)(ESP_DMA_RING_SIZE - __HAL_DMA_GET_COUNTER(&s_hdma_rx));
	if (wr == s_dma_rd) return;

	__disable_irq();
	while (s_dma_rd != wr)
	{
		uint8_t b = s_dma_ring[s_dma_rd];
		s_dma_rd = (uint16_t)((s_dma_rd + 1) % ESP_DMA_RING_SIZE);
		if (esp_rx_len < ESP_RX_BUF_SIZE - 1) {
			esp_rx_buf[esp_rx_len++] = (char)b;
			esp_rx_buf[esp_rx_len] = '\0';   /* 随时保证是合法字符串 */
		} else {
			esp_rx_overflow = 1;             /* 上层缓冲满（2 级防线，极少发生） */
		}
	}
	__enable_irq();
}

/* 初始化：启动 DMA 循环接收（在 MX_USART3_UART_Init 之后调用，两条启动路径都会走到） */
void ESP8266_Init(void)
{
	ESP8266_ClearRx();
	__HAL_UART_CLEAR_OREFLAG(&esp_huart);
	ESP8266_DmaRxStart();
}

/* 发一条 AT 指令，自动补上 \r\n */
void ESP8266_Send(const char *cmd)
{
	HAL_UART_Transmit(&esp_huart, (uint8_t *)cmd, (uint16_t)strlen(cmd), ESP_TX_TIMEOUT);
	HAL_UART_Transmit(&esp_huart, (uint8_t *)"\r\n", 2, ESP_TX_TIMEOUT);
}

/* 原样发送若干字节（不加 \r\n）：AT+CIPSEND 之后送 HTTP 请求用 */
void ESP8266_SendRaw(const uint8_t *buf, uint16_t len)
{
	HAL_UART_Transmit(&esp_huart, (uint8_t *)buf, len, ESP_TX_TIMEOUT);
}

/* 改波特率（AT 固件有的是 115200，有的是 9600，所以要能试）
 * v3：换波特率要重启 UART，先把 DMA 流停掉，初始化完再拉起 */
void ESP8266_SetBaud(uint32_t baud)
{
	ESP8266_DmaRxStop();
	HAL_UART_DeInit(&esp_huart);
	esp_huart.Init.BaudRate = baud;
	if (HAL_UART_Init(&esp_huart) != HAL_OK)
	{
		Error_Handler();
	}
	ESP8266_Init();
}

/* 协商提速：OTA 下载固件时 115200 只有 ~11KB/s，是下载速度的瓶颈。
 * 尝试 AT+UART_CUR=460800；模块不支持（老固件上限 115200）就自动回退。
 * UART_CUR 只改本次上电生效：模块断电重启会回到默认 115200，
 * 所以每次 mqtt 连接前都调一次，用 AT 探测当前实际波特率再决定。 */
void ESP8266_SpeedUp(void)
{
	static uint8_t fast = 0;

	if (fast)
	{
		/* 上次已经是 460800：先探测还通不通（模块重启过就会失联） */
		ESP8266_ClearRx();
		ESP8266_Send("AT");
		if (ESP8266_WaitKeyword("OK", 400) == 1) return;
		ESP8266_SetBaud(115200);        /* 大概率模块重启回到了 115200 */
		fast = 0;
	}

	/* 模块必须先在 115200 上应答正常，才能谈提速 */
	ESP8266_ClearRx();
	ESP8266_Send("AT");
	if (ESP8266_WaitKeyword("OK", 500) != 1) return;

	/* 让模块切到 460800：模块立即生效，OK 应答是以新波特率发的，等不到也不必等 */
	ESP8266_ClearRx();
	ESP8266_Send("AT+UART_CUR=460800,8,1,0,0");
	HAL_Delay(120);
	ESP8266_SetBaud(460800);            /* 本机跟着切，并重开接收中断 */

	ESP8266_ClearRx();
	ESP8266_Send("AT");
	if (ESP8266_WaitKeyword("OK", 500) == 1)
	{
		fast = 1;
		printf(">>> ESP8266 link speed: 460800 baud\r\n");
		return;
	}

	/* 模块不支持 460800：两边都退回 115200 */
	ESP8266_SetBaud(115200);
	ESP8266_Send("AT+UART_CUR=115200,8,1,0,0");
	HAL_Delay(120);
	ESP8266_SetBaud(115200);
	printf(">>> ESP8266 link speed: 115200 (module rejected 460800)\r\n");
}

/* 等关键字出现： 1=等到了  0=超时  -1=模块回 ERROR/FAIL */
int ESP8266_WaitKeyword(const char *key, uint32_t timeout_ms)
{
	uint32_t start = HAL_GetTick();
	while (HAL_GetTick() - start < timeout_ms)
	{
		ESP8266_PollRx();                    /* DMA 环 -> esp_rx_buf */
		if (strstr(esp_rx_buf, key) != NULL) return 1;
		if (strstr(esp_rx_buf, "ERROR") != NULL || strstr(esp_rx_buf, "FAIL") != NULL) return -1;
		if (esp_rx_overflow) break;
		HAL_Delay(5);
	}
	return 0;
}

/* 发一条指令，把结果打印出来，一眼就能看出是哪一步挂了。
 * 发送前先 StashRx 保全：刚到的云端命令进了 stash，MQTT 主循环会取走处理 */
int ESP8266_RunCmd(const char *title, const char *cmd, const char *expect, uint32_t timeout_ms)
{
	int ret;
	printf("\r\n[%s] send : %s\r\n", title, cmd);
	ESP8266_StashRx();
	ESP8266_Send(cmd);
	ret = ESP8266_WaitKeyword(expect, timeout_ms);
	if (ret == 1)      printf("   -> PASS (got \"%s\")\r\n", expect);
	else if (ret == 0) printf("   -> TIMEOUT, no \"%s\"\r\n", expect);
	else               printf("   -> module replied ERROR / FAIL\r\n");
	if (esp_rx_len > 0) printf("   reply: %s\r\n", esp_rx_buf);
	return ret;
}

/* 自动扫描波特率，返回能通的波特率；全不通返回 0 */
uint32_t ESP8266_AutoBaud(void)
{
	static const uint32_t baud_list[] = {115200, 9600, 74880, 57600, 38400};
	uint32_t i;
	for (i = 0; i < sizeof(baud_list) / sizeof(baud_list[0]); i++)
	{
		printf("   try %lu ... ", (unsigned long)baud_list[i]);
		ESP8266_SetBaud(baud_list[i]);
		HAL_Delay(30);
		ESP8266_ClearRx();
		ESP8266_Send("AT");
		if (ESP8266_WaitKeyword("OK", 400) == 1)
		{
			printf("OK!\r\n");
			return baud_list[i];
		}
		printf("no reply\r\n");
	}
	return 0;
}

/* 串口出错（比如溢出）时把接收救回来 —— v3 DMA 模式下只需清标志，接收由 DMA 自动继续 */
void ESP8266_OnError(void)
{
	__HAL_UART_CLEAR_OREFLAG(&esp_huart);
}

/* USART3_IRQHandler 由 CubeMX 生成在 Core/Src/stm32f4xx_it.c：
 *   HAL_UART_IRQHandler(&huart3) -> HAL_UART_RxCpltCallback(app_main.c) -> ESP8266_OnRxIsr()
 * 这里不再定义，避免与生成代码符号冲突 */
