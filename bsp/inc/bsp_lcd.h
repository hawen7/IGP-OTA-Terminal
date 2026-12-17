/**
  ******************************************************************************
  * @file       bsp_lcd.h
  * @author     MyStudy
  * @version    V2.0.0
  * @date       2026-06-04
 * @brief      ILI9341 TFT LCD 驱动（FSMC 16 位并口，时序参考 emWin 移植例程，基于 HAL）
  ******************************************************************************
  */

/****************************  防重复包含  ****************************/
#ifndef __BSP_LCD_H
#define __BSP_LCD_H

/********************************  头文件  ********************************/
#include "stm32f4xx_hal.h"
#include <stdint.h>

/**********************************  宏定义  **********************************/
// LCD 屏幕分辨率（ILI9341）
#define LCD_WIDTH   240
#define LCD_HEIGHT  320

// LCD 复位引脚（PB15，参考 emWin 例程）
#define BSP_LCD_RST_Pin      GPIO_PIN_15
#define BSP_LCD_RST_Port     GPIOB
#define LCD_RST_0()      HAL_GPIO_WritePin(BSP_LCD_RST_Port, BSP_LCD_RST_Pin, GPIO_PIN_RESET)
#define LCD_RST_1()      HAL_GPIO_WritePin(BSP_LCD_RST_Port, BSP_LCD_RST_Pin, GPIO_PIN_SET)

// FSMC 地址映射结构体（NE4 片选, RS=A6，参考 emWin）
typedef volatile struct
{
    uint16_t LCD_REG;   // A6=0: 命令/寄存器
    uint16_t LCD_RAM;   // A6=1: 数据/GRAM
} LCD_TypeDef;

// FSMC Bank1 Sector4 (NE4), A6=RS, offset=0x7E
#define LCD_BASE         ((uint32_t)(0x6C000000 | 0x0000007E))
#define LCD              ((LCD_TypeDef *) LCD_BASE)

// LCD 常用参数
typedef struct
{
    uint16_t width;    // LCD 
    uint16_t height;   // LCD 高度
    uint16_t id;       // LCD ID0x9341=ILI9341
    uint8_t  dir;      // : 0- 1-
    uint16_t wramcmd;  // 写 GRAM 命令 (0x2C)
    uint16_t setxcmd;  //  X  (0x2A)
    uint16_t setycmd;  //  Y  (0x2B)
} LCD_DataStruct;

extern LCD_DataStruct lcd_data;

// 调色板（RGB565 格式）
#define WHITE          0xFFFF
#define BLACK          0x0000
#define BLUE           0x001F
#define BRED           0xF81F
#define GRED           0xFFE0
#define GBLUE          0x07FF
#define RED            0xF800
#define MAGENTA        0xF81F
#define GREEN          0x07E0
#define CYAN           0x7FFF
#define YELLOW         0xFFE0
#define BROWN          0xBC40
#define BRRED          0xFC07
#define GRAY           0x8430
#define DARKBLUE       0x01CF
#define LIGHTBLUE      0x7D7C
#define GRAYBLUE       0x5458
#define LIGHTGREEN     0x841F
#define LIGHTGRAY      0xEF5B
#define LGRAY          0xC618
#define LGRAYBLUE      0xA651
#define LBBLUE         0x2B12


#ifdef __cplusplus
extern "C" {
#endif

/********************************  初始化  ********************************/
void BSP_LCD_Init(void);

/*********************************  功能接口  *********************************/
void LCD_WR_REG(uint16_t regval);
void LCD_WR_DATA(uint16_t data);
uint16_t LCD_RD_DATA(void);
void LCD_WriteReg(uint16_t LCD_Reg, uint16_t LCD_RegValue);
void LCD_WriteRAM_Prepare(void);
void LCD_WriteRAM(uint16_t RGB_Code);

void BSP_LCD_DisplayDir(uint8_t dir);
void BSP_LCD_SetCursor(uint16_t Xpos, uint16_t Ypos);
void BSP_LCD_SetWindow(uint16_t sx, uint16_t sy, uint16_t width, uint16_t height);
void BSP_LCD_ColorFill(uint16_t sx, uint16_t sy, uint16_t ex, uint16_t ey, uint16_t *color);
void BSP_LCD_Clear(uint16_t color);
void BSP_LCD_Fill(uint16_t sx, uint16_t sy, uint16_t ex, uint16_t ey, uint16_t color);
void BSP_LCD_DrawPoint(uint16_t x, uint16_t y, uint16_t color);
void BSP_LCD_DisplayOn(void);
void BSP_LCD_DisplayOff(void);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_LCD_H */

/********************************* 文件结束 *********************************/
