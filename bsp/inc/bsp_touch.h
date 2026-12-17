/**
  ******************************************************************************
  * @file       bsp_touch.h
  * @author     MyStudy
  * @version    V1.0.0
  * @date       2026-06-02
  * @brief      XPT2046 触摸控制模块（GPIO 模拟 SPI）
  ******************************************************************************
  * @attention  使用说明：
  *             1. 先调用 BSP_Touch_Init() 初始化
  *             2. 每个 LVGL 循环中调用 BSP_Touch_Scan(0)
  *             3. 未使用 EEPROM 校准，默认 xfac=1.0, yfac=1.0
  ******************************************************************************
  */

/****************************  防重复包含保护  ****************************/
#ifndef __BSP_TOUCH_H
#define __BSP_TOUCH_H


/********************************  头文件包含  ********************************/
#include "stm32f4xx_hal.h"
#include <stdint.h>


/**********************************  宏定义  **********************************/
// 触摸状态标志
#define TP_PRES_DOWN  0x80  // 触摸屏被按下
#define TP_CATH_PRES  0x40  // 有按键被按下
#define CT_MAX_TOUCH  10    // 电容屏支持的点数

// XPT2046 GPIO 引脚定义
// [原始版本] StdPeriph PBin/PBout 位带实现，转为 HAL GPIO
#define TP_PEN_Pin      GPIO_PIN_1
#define TP_PEN_Port     GPIOB
#define TP_MISO_Pin     GPIO_PIN_2
#define TP_MISO_Port    GPIOB
#define TP_MOSI_Pin     GPIO_PIN_11
#define TP_MOSI_Port    GPIOF
#define TP_SCK_Pin      GPIO_PIN_0
#define TP_SCK_Port     GPIOB
#define TP_CS_Pin       GPIO_PIN_13
#define TP_CS_Port      GPIOC


/**********************************  类型定义  **********************************/
// 触摸屏设备结构体（含校准参数）
typedef struct
{
    uint8_t  (*init)(void);       // 初始化
    uint8_t  (*scan)(uint8_t);    // 扫描函数: 0-屏幕扫描, 1-物理扫描
    uint16_t x[CT_MAX_TOUCH];     // 当前 X 坐标（x[0]为按下点）
    uint16_t y[CT_MAX_TOUCH];     // 当前 Y 坐标（y[0]为按下点）
    uint16_t sta;                 // 触摸状态: b15:1-按下/0-松开 b14:1-有按键
    float    xfac;                // X 校准系数
    float    yfac;                // Y 校准系数
    int16_t  xoff;                // X 偏移量
    int16_t  yoff;                // Y 偏移量
    uint8_t  touchtype;           // 触摸屏类型
} TouchDevStruct;

extern TouchDevStruct tp_dev;


/*********************************  全局变量  *********************************/


/*********************************  函数声明  *********************************/

#ifdef __cplusplus
extern "C" {
#endif
/********************************  初始化函数  ********************************/
/**
 * @brief  触摸屏初始化（XPT2046 GPIO + 默认校准值）
 * @param  无
 * @retval 0-未校准  1-已校准
 * @note   当前版本使用默认校准值 xfac=1.0 yfac=1.0 xoff=0 yoff=0
 */
uint8_t BSP_Touch_Init(void);


/*********************************  功能接口  *********************************/
/**
 * @brief  触摸屏扫描（在 LVGL GUI 任务中调用）
 * @param  tp: 0-屏幕扫描（含校准变换）  1-物理扫描（原始ADC值）
 * @retval 0-无触摸  1-有触摸
 */
uint8_t BSP_Touch_Scan(uint8_t tp);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_TOUCH_H */

/*******************************  头文件结束  *******************************/
