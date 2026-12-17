/**
  * @file    bsp_spi_flash.h
  * @brief   W25Q128（SPI1）驱动 —— 从 main.c 原样搬迁
  */
#ifndef __BSP_SPI_FLASH_H
#define __BSP_SPI_FLASH_H

#include "main.h"

uint8_t SPI1_ReadWriteByte(uint8_t tx_data);
void    W25Q128_WriteEnable(void);
void    W25Q128_WaitBusy(void);
void    W25Q128_EraseSector(uint32_t addr);
void    W25Q128_EraseBlock64K(uint32_t addr);  /* 64KB 块擦(0xD8)，OTA 下载前清空固件区用 */
void    W25Q128_PageWrite(uint32_t addr, uint8_t *pData, uint16_t len);
void    W25Q128_ReadData(uint32_t addr, uint8_t *pData, uint16_t len);
void    W25Q128_BufferWrite(uint32_t addr, uint8_t *pData, uint16_t len);
uint32_t W25Q128_ReadJedecID(void);   /* OTA 诊断用：写之前先确认 SPI 总线通 */

#endif /* __BSP_SPI_FLASH_H */
