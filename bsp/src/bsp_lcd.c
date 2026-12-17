/**
  ******************************************************************************
  * @file       bsp_lcd.c
  * @author     MyStudy
  * @version    V2.0.0
  * @date       2026-06-04
 * @brief      ILI9341 TFT LCD 驱动（FSMC 16 位并口，时序参考 emWin 移植例程，基于 HAL）
  ******************************************************************************
  */

/********************************  头文件  ********************************/
#include "bsp_lcd.h"
#include "bsp_uart_debug.h"
#include <stdio.h>
#define printf app_printf   /* FreeRTOS 下整句加锁打印，防止并发输出花屏 */

/*********************************  全局变量  *********************************/
LCD_DataStruct lcd_data;

/*********************************  私有函数  *********************************/
static void BSP_LCD_GPIO_Init(void);
static void BSP_LCD_FSMC_Init(void);

/****************************  底层读写（参考 emWin 驱动模板）  ****************************/

void LCD_WR_REG(uint16_t regval)
{
    regval = regval;            // 空操作，防止 -O2 把未用参数优化掉
    LCD->LCD_REG = regval;      // 写命令寄存器
}

void LCD_WR_DATA(uint16_t data)
{
    data = data;                // 空操作，防止 -O2 把未用参数优化掉
    LCD->LCD_RAM = data;        // 写数据（GRAM）
}

uint16_t LCD_RD_DATA(void)
{
    uint16_t ram;
    ram = LCD->LCD_RAM;         // 读数据（高位在前，低 8 位有效）
    return ram;
}

void LCD_WriteReg(uint16_t LCD_Reg, uint16_t LCD_RegValue)
{
    LCD->LCD_REG = LCD_Reg;         // 写寄存器地址
    LCD->LCD_RAM = LCD_RegValue;    // 写寄存器值
}

void LCD_WriteRAM_Prepare(void)
{
    LCD->LCD_REG = lcd_data.wramcmd;    // 写 GRAM 命令 (0x2C)
}

void LCD_WriteRAM(uint16_t RGB_Code)
{
    LCD->LCD_RAM = RGB_Code;            // 按 16 位格式写入 GRAM
}

/****************************  LCD GPIO 初始化  ****************************/

static void BSP_LCD_GPIO_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0};

// 使能 GPIO 时钟
    __HAL_RCC_GPIOD_CLK_ENABLE();
    __HAL_RCC_GPIOE_CLK_ENABLE();
    __HAL_RCC_GPIOF_CLK_ENABLE();
    __HAL_RCC_GPIOG_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

// PB15: LCD 复位引脚，默认拉高（不复位）
    GPIO_InitStruct.Pin   = GPIO_PIN_15;
    GPIO_InitStruct.Mode  = GPIO_MODE_OUTPUT_PP;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_MEDIUM;
    HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_15, GPIO_PIN_SET);

    // PD0,1,4,5,8,9,10,14,15 -> AF12 (FSMC  D0-D15 )
    GPIO_InitStruct.Pin   = GPIO_PIN_0 | GPIO_PIN_1 | GPIO_PIN_4 | GPIO_PIN_5
                          | GPIO_PIN_8 | GPIO_PIN_9 | GPIO_PIN_10
                          | GPIO_PIN_14 | GPIO_PIN_15;
    GPIO_InitStruct.Mode  = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF12_FSMC;
    HAL_GPIO_Init(GPIOD, &GPIO_InitStruct);

    // PE7~PE15 -> AF12 (FSMC )
    GPIO_InitStruct.Pin   = GPIO_PIN_7 | GPIO_PIN_8 | GPIO_PIN_9 | GPIO_PIN_10
                          | GPIO_PIN_11 | GPIO_PIN_12 | GPIO_PIN_13
                          | GPIO_PIN_14 | GPIO_PIN_15;
    GPIO_InitStruct.Mode  = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF12_FSMC;
    HAL_GPIO_Init(GPIOE, &GPIO_InitStruct);

// PF12 -> AF12 (FSMC_A6, RS 命令/数据选择线)
    GPIO_InitStruct.Pin   = GPIO_PIN_12;
    GPIO_InitStruct.Mode  = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF12_FSMC;
    HAL_GPIO_Init(GPIOF, &GPIO_InitStruct);

// PG12 -> AF12 (FSMC_NE4, CS 片选)
    GPIO_InitStruct.Pin   = GPIO_PIN_12;
    GPIO_InitStruct.Mode  = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF12_FSMC;
    HAL_GPIO_Init(GPIOG, &GPIO_InitStruct);
}

/****************************  LCD FSMC 初始化  ****************************/

static void BSP_LCD_FSMC_Init(void)
{
    SRAM_HandleTypeDef hsram = {0};
    FMC_NORSRAM_TimingTypeDef ReadTiming = {0};
    FMC_NORSRAM_TimingTypeDef WriteTiming = {0};

    __HAL_RCC_FSMC_CLK_ENABLE();

    // FSMC Bank1 NORSRAM4 (NE4)
    hsram.Instance  = FSMC_NORSRAM_DEVICE;
    hsram.Extended  = FSMC_NORSRAM_EXTENDED_DEVICE;
    hsram.Init.NSBank             = FSMC_NORSRAM_BANK4;
    hsram.Init.DataAddressMux     = FSMC_DATA_ADDRESS_MUX_DISABLE;
    hsram.Init.MemoryType         = FSMC_MEMORY_TYPE_SRAM;
    hsram.Init.MemoryDataWidth    = FSMC_NORSRAM_MEM_BUS_WIDTH_16;
    hsram.Init.BurstAccessMode    = FSMC_BURST_ACCESS_MODE_DISABLE;
    hsram.Init.WaitSignalPolarity = FSMC_WAIT_SIGNAL_POLARITY_LOW;
    hsram.Init.WaitSignalActive   = FSMC_WAIT_TIMING_BEFORE_WS;
    hsram.Init.WriteOperation     = FSMC_WRITE_OPERATION_ENABLE;
    hsram.Init.WaitSignal         = FSMC_WAIT_SIGNAL_DISABLE;
    hsram.Init.ExtendedMode       = FSMC_EXTENDED_MODE_ENABLE;
    hsram.Init.AsynchronousWait   = FSMC_ASYNCHRONOUS_WAIT_DISABLE;
    hsram.Init.WriteBurst         = FSMC_WRITE_BURST_DISABLE;
    hsram.Init.ContinuousClock    = FSMC_CONTINUOUS_CLOCK_SYNC_ONLY;
    hsram.Init.PageSize           = FSMC_PAGE_SIZE_NONE;

// 读时序 ADDSET=15, DATAST=60（参考 emWin 验证过的参数）
    ReadTiming.AddressSetupTime       = 0x0F;
    ReadTiming.AddressHoldTime        = 0x00;
    ReadTiming.DataSetupTime          = 60;
    ReadTiming.BusTurnAroundDuration  = 0x00;
    ReadTiming.CLKDivision            = 0x00;
    ReadTiming.DataLatency            = 0x00;
    ReadTiming.AccessMode             = FSMC_ACCESS_MODE_A;

// 写时序 ADDSET=9, ADDHLD=0, DATAST=8（参考 emWin 验证过的参数）
    WriteTiming.AddressSetupTime      = 9;
    WriteTiming.AddressHoldTime       = 0x00;
    WriteTiming.DataSetupTime         = 8;
    WriteTiming.BusTurnAroundDuration = 0x00;
    WriteTiming.CLKDivision           = 0x00;
    WriteTiming.DataLatency           = 0x00;
    WriteTiming.AccessMode            = FSMC_ACCESS_MODE_A;

    HAL_SRAM_Init(&hsram, &ReadTiming, &WriteTiming);

// 参考 emWin: 初始化阶段用一组更快的读写时序 (ADDSET=3, DATAST=2)
    FSMC_Bank1E->BWTR[6] &= ~(0x0F << 0);   //  ADDSET
    FSMC_Bank1E->BWTR[6] &= ~(0x0F << 8);   //  DATAST
    FSMC_Bank1E->BWTR[6] |= 3 << 0;         // ADDSET = 3 HCLK (18ns)
    FSMC_Bank1E->BWTR[6] |= 2 << 8;         // DATAST = 2 HCLK (12ns)
}

/****************************  LCD 显示控制  ****************************/

void BSP_LCD_DisplayDir(uint8_t dir)
{
    lcd_data.dir = dir;

    if (dir == 0)   // 竖屏（默认，240x320）
    {
        lcd_data.width  = 240;
        lcd_data.height = 320;
        lcd_data.wramcmd = 0x2C;
        lcd_data.setxcmd = 0x2A;
        lcd_data.setycmd = 0x2B;
        LCD_WR_REG(0x36);
        LCD_WR_DATA(0x08);  // BGR=1, MX=0: 竖屏左右方向正常（参考 emWin）
    }
    else            //  320x240
    {
        lcd_data.width  = 320;
        lcd_data.height = 240;
        lcd_data.wramcmd = 0x2C;
        lcd_data.setxcmd = 0x2A;
        lcd_data.setycmd = 0x2B;
        LCD_WR_REG(0x36);
        LCD_WR_DATA(0x68);  // MV=1, MX=1, BGR=1 + 水平翻转（横屏用）
    }
}

void BSP_LCD_SetCursor(uint16_t Xpos, uint16_t Ypos)
{
    LCD_WR_REG(lcd_data.setxcmd);
    LCD_WR_DATA(Xpos >> 8);
    LCD_WR_DATA(Xpos & 0xFF);
    LCD_WR_REG(lcd_data.setycmd);
    LCD_WR_DATA(Ypos >> 8);
    LCD_WR_DATA(Ypos & 0xFF);
}

void BSP_LCD_SetWindow(uint16_t sx, uint16_t sy, uint16_t width, uint16_t height)
{
    uint16_t ex = sx + width - 1;
    uint16_t ey = sy + height - 1;

    LCD_WR_REG(lcd_data.setxcmd);       // 0x2A CASET
    LCD_WR_DATA(sx >> 8);
    LCD_WR_DATA(sx & 0xFF);
    LCD_WR_DATA(ex >> 8);
    LCD_WR_DATA(ex & 0xFF);

    LCD_WR_REG(lcd_data.setycmd);       // 0x2B PASET
    LCD_WR_DATA(sy >> 8);
    LCD_WR_DATA(sy & 0xFF);
    LCD_WR_DATA(ey >> 8);
    LCD_WR_DATA(ey & 0xFF);
}

void BSP_LCD_ColorFill(uint16_t sx, uint16_t sy, uint16_t ex, uint16_t ey, uint16_t *color)
{
    uint32_t pixel_count = (uint32_t)(ex - sx + 1) * (ey - sy + 1);
    uint32_t i;
    uint16_t fill_w = (uint16_t)(ex - sx + 1);
    uint16_t fill_h = (uint16_t)(ey - sy + 1);

    BSP_LCD_SetWindow(sx, sy, fill_w, fill_h);
    LCD_WriteRAM_Prepare();
    for (i = 0; i < pixel_count; i++)
    {
        LCD->LCD_RAM = color[i];    // 按 16 位写入像素
    }
}

void BSP_LCD_Clear(uint16_t color)
{
    uint32_t index = 0;
    uint32_t totalpoint = (uint32_t)lcd_data.width * lcd_data.height;

    BSP_LCD_SetCursor(0x00, 0x0000);
    LCD_WriteRAM_Prepare();
    for (index = 0; index < totalpoint; index++)
    {
        LCD->LCD_RAM = color;       // 按 16 位写入像素
    }
}

void BSP_LCD_Fill(uint16_t xState, uint16_t yState, uint16_t xEnd, uint16_t yEnd, uint16_t color)
{
    uint16_t i, j;
    uint16_t xlen = xEnd - xState + 1;

    for (i = yState; i <= yEnd; i++)
    {
        BSP_LCD_SetCursor(xState, i);
        LCD_WriteRAM_Prepare();
        for (j = 0; j < xlen; j++)
        {
            LCD->LCD_RAM = color;   // 按 16 位写入像素
        }
    }
}

void BSP_LCD_DrawPoint(uint16_t x, uint16_t y, uint16_t color)
{
    BSP_LCD_SetCursor(x, y);
    LCD_WriteRAM_Prepare();
    LCD->LCD_RAM = color;
}

void BSP_LCD_DisplayOn(void)
{
    LCD_WR_REG(0x29);
}

void BSP_LCD_DisplayOff(void)
{
    LCD_WR_REG(0x28);
}

/****************************  LCD 总初始化（ILI9341）  ****************************/

void BSP_LCD_Init(void)
{
    printf("1. GPIO Init...\r\n");
    BSP_LCD_GPIO_Init();

    printf("2. FSMC Init...\r\n");
    BSP_LCD_FSMC_Init();

// LCD 硬件复位
    printf("3. LCD Reset...\r\n");
    LCD_RST_0();
    HAL_Delay(50);
    LCD_RST_1();
    HAL_Delay(50);

// 强制指定 ILI9341 ID（读 ID 不可靠时直接赋值）
    lcd_data.id = 0x9341;
    printf("   LCD ID: 0x%04X (forced)\r\n", lcd_data.id);

    printf("4. ILI9341 Reg Init...\r\n");

// ILI9341 寄存器初始化序列（参考 emWin 验证过的配置）
    LCD_WR_REG(0xCF);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0xC1);
    LCD_WR_DATA(0x30);
    LCD_WR_REG(0xED);
    LCD_WR_DATA(0x64);
    LCD_WR_DATA(0x03);
    LCD_WR_DATA(0x12);
    LCD_WR_DATA(0x81);
    LCD_WR_REG(0xE8);
    LCD_WR_DATA(0x85);
    LCD_WR_DATA(0x10);
    LCD_WR_DATA(0x7A);
    LCD_WR_REG(0xCB);
    LCD_WR_DATA(0x39);
    LCD_WR_DATA(0x2C);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x34);
    LCD_WR_DATA(0x02);
    LCD_WR_REG(0xF7);
    LCD_WR_DATA(0x20);
    LCD_WR_REG(0xEA);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x00);
    LCD_WR_REG(0xC0);    // Power control
    LCD_WR_DATA(0x1B);   // VRH[5:0]
    LCD_WR_REG(0xC1);    // Power control
    LCD_WR_DATA(0x01);   // SAP[2:0];BT[3:0]
    LCD_WR_REG(0xC5);    // VCM control
    LCD_WR_DATA(0x30);
    LCD_WR_DATA(0x30);
    LCD_WR_REG(0xC7);    // VCM control2
    LCD_WR_DATA(0xB7);
    LCD_WR_REG(0x36);    // Memory Access Control
    LCD_WR_DATA(0x48);
    LCD_WR_REG(0x3A);
    LCD_WR_DATA(0x55);
    LCD_WR_REG(0xB1);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x1A);
    LCD_WR_REG(0xB6);    // Display Function Control
    LCD_WR_DATA(0x0A);
    LCD_WR_DATA(0xA2);
    LCD_WR_REG(0xF2);    // 3Gamma Function Disable
    LCD_WR_DATA(0x00);
    LCD_WR_REG(0x26);    // Gamma curve selected
    LCD_WR_DATA(0x01);
    LCD_WR_REG(0xE0);    // Set Positive Gamma
    LCD_WR_DATA(0x0F);
    LCD_WR_DATA(0x2A);
    LCD_WR_DATA(0x28);
    LCD_WR_DATA(0x08);
    LCD_WR_DATA(0x0E);
    LCD_WR_DATA(0x08);
    LCD_WR_DATA(0x54);
    LCD_WR_DATA(0xA9);
    LCD_WR_DATA(0x43);
    LCD_WR_DATA(0x0A);
    LCD_WR_DATA(0x0F);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x00);
    LCD_WR_REG(0xE1);    // Set Negative Gamma
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x15);
    LCD_WR_DATA(0x17);
    LCD_WR_DATA(0x07);
    LCD_WR_DATA(0x11);
    LCD_WR_DATA(0x06);
    LCD_WR_DATA(0x2B);
    LCD_WR_DATA(0x56);
    LCD_WR_DATA(0x3C);
    LCD_WR_DATA(0x05);
    LCD_WR_DATA(0x10);
    LCD_WR_DATA(0x0F);
    LCD_WR_DATA(0x3F);
    LCD_WR_DATA(0x3F);
    LCD_WR_DATA(0x0F);
    LCD_WR_REG(0x2B);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x01);
    LCD_WR_DATA(0x3F);
    LCD_WR_REG(0x2A);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0x00);
    LCD_WR_DATA(0xEF);
    LCD_WR_REG(0x11);    // Exit Sleep
    HAL_Delay(120);
    LCD_WR_REG(0x29);    // Display On

    // 默认横屏
    BSP_LCD_DisplayDir(1);

    printf("5. Clear RED...\r\n");
    BSP_LCD_Clear(RED);
    printf("6. Done!\r\n");
}

/********************************* 文件结束 *********************************/
