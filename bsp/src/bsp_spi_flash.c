/**
  * @file    bsp_spi_flash.c
  * @brief   W25Q128（SPI1）驱动 —— 代码内容与 main.c 完全一致，未做修改
  */
#include "bsp_spi_flash.h"
#include "spi.h"      /* hspi1 */
#include <stdio.h>

/* ---------------- W25Q128 指令 ---------------- */
#define W25Q_WriteEnable   0x06  //写使能
#define W25Q_ReadStatus    0x05  //读状态寄存器
#define W25Q_ReadData      0x03  //读数据
#define W25Q_PageProgram   0x02  //页编程
#define W25Q_SectorErase   0x20  //扇区排除
#define W25Q_JedecID       0x9F  //读ID

/* SPI 传输失败计数（诊断用：只打印前 3 次，防止刷屏） */
static uint32_t spi_err_cnt = 0;

uint8_t SPI1_ReadWriteByte(uint8_t tx_data)
{
	uint8_t rx_data = 0;
	if (HAL_SPI_TransmitReceive(&hspi1, &tx_data, &rx_data, 1, 100) != HAL_OK)
	{
		spi_err_cnt++;
		if (spi_err_cnt <= 3)
			printf("[W25Q] SPI xfer FAIL #%lu\r\n", (unsigned long)spi_err_cnt);
	}
	return rx_data;
}

/* 读 JEDEC ID（0x9F）：正常应返回 0xEF4018。OTA 写入前先调它，
 * 一次就能判断 SPI 在当前程序里通不通（读回 0x000000/0xFFFFFF = 总线异常） */
uint32_t W25Q128_ReadJedecID(void)
{
	uint32_t id = 0;
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
	SPI1_ReadWriteByte(W25Q_JedecID);
	id  = (uint32_t)SPI1_ReadWriteByte(0xFF) << 16;
	id |= (uint32_t)SPI1_ReadWriteByte(0xFF) << 8;
	id |= (uint32_t)SPI1_ReadWriteByte(0xFF);
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
	return id;
}
//2.写使能
void W25Q128_WriteEnable(void)
{
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
	SPI1_ReadWriteByte(W25Q_WriteEnable);
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
}
//3.等待空闲（加 500ms 超时：页写最快 3ms、扇区擦最快 45ms，超时即总线/芯片异常）
void W25Q128_WaitBusy(void)
{
	uint8_t status = 0;
	uint32_t start = HAL_GetTick();

	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
	SPI1_ReadWriteByte(W25Q_ReadStatus);
	do {
			status = SPI1_ReadWriteByte(0xFF);
			if (HAL_GetTick() - start > 500UL)
			{
				HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
				printf("[W25Q] WaitBusy TIMEOUT, status=0x%02X (0xFF=没读到芯片)\r\n", status);
				return;
			}
	} while ((status & 0x01) == 0x01);
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
}
//4.扇区擦除
void W25Q128_EraseSector(uint32_t addr)
{
	W25Q128_WriteEnable(); //开锁
	W25Q128_WaitBusy();
	
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
	SPI1_ReadWriteByte(W25Q_SectorErase);
	//发送24位地址
	SPI1_ReadWriteByte((uint8_t)((addr >> 16) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)((addr >> 8) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)(addr & 0xFF));
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port,FLASH_CS_Pin, GPIO_PIN_SET);
	
	W25Q128_WaitBusy();   //等待擦除完成
}
//4.5 64KB 块擦除（0xD8）：一个块顶 16 个 4KB 扇区，OTA 下载前清固件区用它，快 5 倍以上
void W25Q128_EraseBlock64K(uint32_t addr)
{
	W25Q128_WriteEnable();
	W25Q128_WaitBusy();

	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
	SPI1_ReadWriteByte(0xD8);
	SPI1_ReadWriteByte((uint8_t)((addr >> 16) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)((addr >> 8) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)(addr & 0xFF));
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);

	W25Q128_WaitBusy();
}
//5.页写入
void W25Q128_PageWrite(uint32_t addr, uint8_t *pData, uint16_t len)
{
	W25Q128_WriteEnable();
	
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
	SPI1_ReadWriteByte(W25Q_PageProgram);
	SPI1_ReadWriteByte((uint8_t)((addr >> 16) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)((addr >> 8) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)(addr & 0xFF));
	
	for (uint16_t i = 0; i < len; i++) /* uint16_t：len 最大 256，uint8_t 会在 255 后溢出归零造成死循环 */
	{
		SPI1_ReadWriteByte(pData[i]); //逐个字节塞进去
	}
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
	
	W25Q128_WaitBusy(); //等待写入完成
}
//6.读取数据
void W25Q128_ReadData(uint32_t addr, uint8_t *pData, uint16_t len)
{
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
	SPI1_ReadWriteByte(W25Q_ReadData);
	SPI1_ReadWriteByte((uint8_t)((addr >> 16) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)((addr >> 8) & 0xFF));
	SPI1_ReadWriteByte((uint8_t)(addr & 0xFF));
	
	for (uint16_t i = 0; i < len; i++)
	{
		pData[i] = SPI1_ReadWriteByte(0xFF);
	}
	HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
}
//核心升级 自动跨页写入函数，彻底解决256字节限制
void W25Q128_BufferWrite(uint32_t addr, uint8_t *pData, uint16_t len)
{
	uint16_t page_remain = 256 - (addr % 256);
	uint16_t write_len = 0;
	
	while(len > 0) 
	{
		//如果剩余长度大于当前页可写长度，就写满这一页 
		if (len > page_remain) write_len = page_remain;
		else write_len = len; //否则就写剩下的
		//调用页写入函数
		W25Q128_PageWrite(addr, pData, write_len);
		
		addr += write_len;
		pData += write_len;
		len -= write_len;
		page_remain = 256; //下一页肯定能写满256个
	}
}
