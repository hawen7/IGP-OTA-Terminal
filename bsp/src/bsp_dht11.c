/**
  * @file    bsp_dht11.c
  * @brief   DHT11 单总线驱动（DATA=PG9，板载 R13=4.7K 上拉到 3.3V）
  *
  *  协议（学生版精讲）：
  *    1. 主机拉低 >=18ms  -> 释放总线(上拉变高)
  *    2. DHT11 应答：80us低 + 80us高
  *    3. 连发 40 位：每位 50us低 起头，随后高电平 26~28us=0 / 70us=1
  *    4. 40位 = 湿度整+湿小+温整+温小+校验和(前4字节之和低8位)
  *
  *  微秒计时用内核 DWT 周期计数器（168MHz，1 tick = 5.95ns），不占外设。
  *  时序敏感段（约 4ms）用临界区保护，防止 RTOS 任务切换打断微秒级波形。
  */
#include "bsp_dht11.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"

#define DHT11_PORT   GPIOG
#define DHT11_PIN    GPIO_PIN_9
#define DHT11_PORT_CLK_ENABLE()  __HAL_RCC_GPIOG_CLK_ENABLE()

/* ---------- DWT 微秒计时 ---------- */
static void dwt_init(void)
{
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;   /* 打开调试计数器使能 */
	DWT->CYCCNT       = 0;
	DWT->CTRL        |= DWT_CTRL_CYCCNTENA_Msk;
}

static void dly_us(uint32_t us)
{
	uint32_t start = DWT->CYCCNT;
	while ((DWT->CYCCNT - start) < us * SystemCoreClock / 1000000U) { }
}

/* ---------- GPIO 方向切换 ---------- */
static void dht_out_mode(void)     /* 推挽输出（发起始信号用） */
{
	GPIO_InitTypeDef g = {0};
	g.Pin = DHT11_PIN; g.Mode = GPIO_MODE_OUTPUT_PP; g.Pull = GPIO_NOPULL;
	g.Speed = GPIO_SPEED_FREQ_HIGH;
	HAL_GPIO_Init(DHT11_PORT, &g);
}
static void dht_in_mode(void)      /* 浮空输入（读数据，外部上拉保高） */
{
	GPIO_InitTypeDef g = {0};
	g.Pin = DHT11_PIN; g.Mode = GPIO_MODE_INPUT; g.Pull = GPIO_NOPULL;
	HAL_GPIO_Init(DHT11_PORT, &g);
}
#define DQ_READ()  HAL_GPIO_ReadPin(DHT11_PORT, DHT11_PIN)
#define DQ_W(v)    HAL_GPIO_WritePin(DHT11_PORT, DHT11_PIN, (v))

/* 在临界区内等待数据线到达指定电平，超时返回 -1（单位 us） */
static int wait_level(GPIO_PinState s, uint32_t timeout_us)
{
	uint32_t t0 = DWT->CYCCNT;
	while (DQ_READ() != s)
	{
		if ((DWT->CYCCNT - t0) / (SystemCoreClock / 1000000U) > timeout_us)
			return -1;
	}
	return 0;
}

/* ---------- 初始化 ---------- */
void DHT11_Init(void)
{
	dwt_init();
	DHT11_PORT_CLK_ENABLE();          /* GPIOG 时钟（gpio.c 里也开过，双保险） */
	dht_out_mode();
	DQ_W(GPIO_PIN_SET);               /* 空闲态拉高 */
}

/* ---------- 读一次温湿度 ---------- */
int DHT11_Read(int32_t *temp_x10, int32_t *hum_x10)
{
	uint8_t  b[5] = {0};
	uint32_t i;
	uint32_t us;
	uint32_t tick_per_us = SystemCoreClock / 1000000U;

	/* 1) 起始信号：拉低 >=18ms（osDelay 让出 CPU，不浪费算力） */
	dht_out_mode();
	DQ_W(GPIO_PIN_RESET);
	osDelay(20);
	DQ_W(GPIO_PIN_SET);
	dly_us(30);
	dht_in_mode();

	/* 1.5) 空闲电平自检：释放总线后应由外部上拉保持高。
	   若读到低 -> 数据线没接上拉/接错脚/短路，传感器无法工作 */
	if (DQ_READ() == GPIO_PIN_RESET)
		return -10;   /* 总线卡在低电平：查接线 */

	/* 2~3) 时序敏感段：应答 + 40 位数据，约 4ms，关调度保波形 */
	taskENTER_CRITICAL();

	/* 各步骤返回码：-11=无应答低  -12=无应答高  -13=数据段未开始
	   -14=位低电平超时  -15=位高电平超时  -20=校验和错  0=成功 */
	if (wait_level(GPIO_PIN_RESET, 200) != 0)   /* 等应答 80us 低（放宽到 200us） */
		{ taskEXIT_CRITICAL(); return -11; }
	if (wait_level(GPIO_PIN_SET,   200) != 0)   /* 等应答 80us 高 */
		{ taskEXIT_CRITICAL(); return -12; }
	if (wait_level(GPIO_PIN_RESET, 200) != 0)   /* 应答高结束，进入数据段 */
		{ taskEXIT_CRITICAL(); return -13; }

	for (i = 0; i < 40; i++)
	{
		if (wait_level(GPIO_PIN_SET,   200) != 0)   /* 50us 低结束 -> 位开始 */
			{ taskEXIT_CRITICAL(); return -14; }

		us = DWT->CYCCNT;                            /* 记下高电平起点 */
		if (wait_level(GPIO_PIN_RESET, 300) != 0)    /* 等高电平结束 */
			{ taskEXIT_CRITICAL(); return -15; }

		b[i / 8] <<= 1;
		if ((DWT->CYCCNT - us) / tick_per_us > 40)   /* 高电平 >40us 判 1 */
			b[i / 8] |= 1;
	}

	taskEXIT_CRITICAL();

	/* 4) 校验和：前 4 字节之和的低 8 位 */
	if ((uint8_t)(b[0] + b[1] + b[2] + b[3]) != b[4])
		return -20;

	*hum_x10  = (int32_t)b[0] * 10 + (b[1] & 0x0F);
	*temp_x10 = (int32_t)b[2] * 10 + (b[3] & 0x0F);

	/* 总线拉回空闲高电平，方便下一次 */
	dht_out_mode();
	DQ_W(GPIO_PIN_SET);
	return 0;
}
