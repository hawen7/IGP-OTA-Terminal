/**
  ******************************************************************************
  * @file       bsp_touch.c
  * @author     MyStudy
  * @version    V1.2.0
  * @date       2026-10-15
  * @brief      XPT2046 触摸控制驱动（GPIO 模拟 SPI）
  ******************************************************************************
  * @attention
  *
  * XPT2046 接线：
  *
  *      CLK   -> PB0
  *      PEN   -> PB1
  *      MISO  -> PB2
  *      MOSI  -> PF11
  *      CS    -> PC13
  *
  * 当前特点：
  *
  * 1. GPIO 模拟 SPI
  * 2. DWT 微秒延时
  * 3. 每轴 5 次采样
  * 4. 去掉最大最小值后求平均
  * 5. 实时扫描只调用一次 TP_Read_XY()
  * 6. PEN 仍为低时，即使偶发 ADC 失败，也维持按下状态
  * 7. 松开以后保留最后一次有效坐标
  *
  ******************************************************************************
  */


/******************************** 头文件包含 ********************************/

#include "bsp_touch.h"
#include "bsp_lcd.h"


/******************************** 全局变量 ********************************/

TouchDevStruct tp_dev =
{
    BSP_Touch_Init,     /* init */
    BSP_Touch_Scan,     /* scan */

    {0},                /* x[] */
    {0},                /* y[] */

    0,                  /* sta */

    1.0f,               /* xfac */
    1.0f,               /* yfac */

    0,                  /* xoff */
    0,                  /* yoff */

    0                   /* touchtype */
};


/*
 * XPT2046 ADC读取命令
 *
 * 0xD0 -> X
 * 0x90 -> Y
 */
static uint8_t CMD_RDX = 0xD0;
static uint8_t CMD_RDY = 0x90;


/******************************** 参数定义 ********************************/

/*
 * 每个轴连续读取5次
 */
#define READ_TIMES      5


/*
 * 排序以后：
 *
 * 丢掉最小1个
 * 丢掉最大1个
 *
 * 剩余3个求平均
 */
#define LOST_VAL        1


/*
 * XPT2046理论ADC：
 *
 * 0 ~ 4095
 *
 * 这里稍微过滤掉极端异常值。
 */
#define TP_ADC_MIN      100
#define TP_ADC_MAX      4000


/******************************** 私有函数声明 ********************************/

static void BSP_Touch_GPIO_Init(void);

static void TP_Write_Byte(uint8_t num);

static uint16_t TP_Read_AD(uint8_t CMD);

static uint16_t TP_Read_XOY(uint8_t xy);

static uint8_t TP_Read_XY(
    uint16_t *x,
    uint16_t *y
);

static uint8_t TP_ADC_IsValid(
    uint16_t value
);


/*******************************************************************************
 * DWT微秒延时
 ******************************************************************************/

static void TP_DWT_Init(void)
{
    /*
     * 打开 DWT Trace
     */
    CoreDebug->DEMCR |=
        CoreDebug_DEMCR_TRCENA_Msk;


    /*
     * 清零计数器
     */
    DWT->CYCCNT = 0;


    /*
     * 启动 CYCCNT
     */
    DWT->CTRL |=
        DWT_CTRL_CYCCNTENA_Msk;
}


static void DWT_Delay_us(uint32_t us)
{
    uint32_t start;
    uint32_t ticks;


    start =
        DWT->CYCCNT;


    ticks =
        (SystemCoreClock / 1000000U) * us;


    while(
        (uint32_t)(DWT->CYCCNT - start)
        <
        ticks
    )
    {
        __NOP();
    }
}


/*******************************************************************************
 * GPIO初始化
 ******************************************************************************/

static void BSP_Touch_GPIO_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0};


    /**************************************************************************
     * 1. 打开GPIO时钟
     **************************************************************************/

    __HAL_RCC_GPIOB_CLK_ENABLE();

    __HAL_RCC_GPIOC_CLK_ENABLE();

    __HAL_RCC_GPIOF_CLK_ENABLE();


    /**************************************************************************
     * 2. PB1 = PEN
     *    PB2 = MISO
     *
     * 输入上拉
     **************************************************************************/

    GPIO_InitStruct.Pin =
        GPIO_PIN_1 |
        GPIO_PIN_2;

    GPIO_InitStruct.Mode =
        GPIO_MODE_INPUT;

    GPIO_InitStruct.Pull =
        GPIO_PULLUP;

    GPIO_InitStruct.Speed =
        GPIO_SPEED_FREQ_VERY_HIGH;


    HAL_GPIO_Init(
        GPIOB,
        &GPIO_InitStruct
    );


    /**************************************************************************
     * 3. PB0 = CLK
     **************************************************************************/

    GPIO_InitStruct.Pin =
        GPIO_PIN_0;

    GPIO_InitStruct.Mode =
        GPIO_MODE_OUTPUT_PP;

    GPIO_InitStruct.Pull =
        GPIO_NOPULL;

    GPIO_InitStruct.Speed =
        GPIO_SPEED_FREQ_VERY_HIGH;


    HAL_GPIO_Init(
        GPIOB,
        &GPIO_InitStruct
    );


    /**************************************************************************
     * 4. PC13 = CS
     **************************************************************************/

    GPIO_InitStruct.Pin =
        GPIO_PIN_13;

    GPIO_InitStruct.Mode =
        GPIO_MODE_OUTPUT_PP;

    GPIO_InitStruct.Pull =
        GPIO_NOPULL;

    GPIO_InitStruct.Speed =
        GPIO_SPEED_FREQ_VERY_HIGH;


    HAL_GPIO_Init(
        GPIOC,
        &GPIO_InitStruct
    );


    /**************************************************************************
     * 5. PF11 = MOSI
     **************************************************************************/

    GPIO_InitStruct.Pin =
        GPIO_PIN_11;

    GPIO_InitStruct.Mode =
        GPIO_MODE_OUTPUT_PP;

    GPIO_InitStruct.Pull =
        GPIO_NOPULL;

    GPIO_InitStruct.Speed =
        GPIO_SPEED_FREQ_VERY_HIGH;


    HAL_GPIO_Init(
        GPIOF,
        &GPIO_InitStruct
    );


    /**************************************************************************
     * XPT2046 空闲电平
     **************************************************************************/

    /*
     * CS 拉高：不选中
     */
    HAL_GPIO_WritePin(
        TP_CS_Port,
        TP_CS_Pin,
        GPIO_PIN_SET
    );


    /*
     * CLK 空闲高
     */
    HAL_GPIO_WritePin(
        TP_SCK_Port,
        TP_SCK_Pin,
        GPIO_PIN_SET
    );


    /*
     * MOSI 空闲高
     */
    HAL_GPIO_WritePin(
        TP_MOSI_Port,
        TP_MOSI_Pin,
        GPIO_PIN_SET
    );
}


/*******************************************************************************
 * GPIO模拟SPI：写1字节
 ******************************************************************************/

static void TP_Write_Byte(uint8_t num)
{
    uint8_t count;


    for(count = 0; count < 8; count++)
    {
        /**********************************************************************
         * MSB First
         **********************************************************************/

        if(num & 0x80)
        {
            HAL_GPIO_WritePin(
                TP_MOSI_Port,
                TP_MOSI_Pin,
                GPIO_PIN_SET
            );
        }
        else
        {
            HAL_GPIO_WritePin(
                TP_MOSI_Port,
                TP_MOSI_Pin,
                GPIO_PIN_RESET
            );
        }


        num <<= 1;


        /**********************************************************************
         * 产生SPI时钟
         **********************************************************************/

        HAL_GPIO_WritePin(
            TP_SCK_Port,
            TP_SCK_Pin,
            GPIO_PIN_RESET
        );


        DWT_Delay_us(1);


        HAL_GPIO_WritePin(
            TP_SCK_Port,
            TP_SCK_Pin,
            GPIO_PIN_SET
        );


        DWT_Delay_us(1);
    }
}


/*******************************************************************************
 * 读取一次 XPT2046 ADC
 *
 * 返回：
 *
 * 0 ~ 4095
 ******************************************************************************/

static uint16_t TP_Read_AD(uint8_t CMD)
{
    uint8_t count;

    uint16_t Num = 0;


    /**************************************************************************
     * 1. SPI事务开始
     **************************************************************************/

    HAL_GPIO_WritePin(
        TP_SCK_Port,
        TP_SCK_Pin,
        GPIO_PIN_RESET
    );


    HAL_GPIO_WritePin(
        TP_MOSI_Port,
        TP_MOSI_Pin,
        GPIO_PIN_RESET
    );


    HAL_GPIO_WritePin(
        TP_CS_Port,
        TP_CS_Pin,
        GPIO_PIN_RESET
    );


    /**************************************************************************
     * 2. 发送X/Y读取命令
     **************************************************************************/

    TP_Write_Byte(CMD);


    /*
     * 等待ADC转换
     */
    DWT_Delay_us(6);


    /**************************************************************************
     * 3. 额外产生一个时钟
     *
     * 跳过 BUSY / 空位
     **************************************************************************/

    HAL_GPIO_WritePin(
        TP_SCK_Port,
        TP_SCK_Pin,
        GPIO_PIN_RESET
    );


    DWT_Delay_us(1);


    HAL_GPIO_WritePin(
        TP_SCK_Port,
        TP_SCK_Pin,
        GPIO_PIN_SET
    );


    DWT_Delay_us(1);


    HAL_GPIO_WritePin(
        TP_SCK_Port,
        TP_SCK_Pin,
        GPIO_PIN_RESET
    );


    /**************************************************************************
     * 4. 读取16bit
     **************************************************************************/

    for(count = 0; count < 16; count++)
    {
        Num <<= 1;


        HAL_GPIO_WritePin(
            TP_SCK_Port,
            TP_SCK_Pin,
            GPIO_PIN_RESET
        );


        DWT_Delay_us(1);


        HAL_GPIO_WritePin(
            TP_SCK_Port,
            TP_SCK_Pin,
            GPIO_PIN_SET
        );


        /*
         * 读取MISO
         */
        if(
            HAL_GPIO_ReadPin(
                TP_MISO_Port,
                TP_MISO_Pin
            )
            ==
            GPIO_PIN_SET
        )
        {
            Num++;
        }


        DWT_Delay_us(1);
    }


    /**************************************************************************
     * 5. XPT2046有效数据为12bit
     **************************************************************************/

    Num >>= 4;


    /**************************************************************************
     * 6. 释放CS
     **************************************************************************/

    HAL_GPIO_WritePin(
        TP_CS_Port,
        TP_CS_Pin,
        GPIO_PIN_SET
    );


    return Num;
}


/*******************************************************************************
 * 判断ADC值是否合法
 ******************************************************************************/

static uint8_t TP_ADC_IsValid(uint16_t value)
{
    if(value < TP_ADC_MIN)
    {
        return 0;
    }


    if(value > TP_ADC_MAX)
    {
        return 0;
    }


    return 1;
}


/*******************************************************************************
 * 单轴多次读取 + 排序滤波
 ******************************************************************************/

static uint16_t TP_Read_XOY(uint8_t xy)
{
    uint16_t i;
    uint16_t j;

    uint16_t buf[READ_TIMES];

    uint32_t sum = 0;

    uint16_t temp;


    /**************************************************************************
     * 1. 连续采样5次
     **************************************************************************/

    for(i = 0; i < READ_TIMES; i++)
    {
        buf[i] =
            TP_Read_AD(xy);
    }


    /**************************************************************************
     * 2. 从小到大排序
     **************************************************************************/

    for(i = 0; i < READ_TIMES - 1; i++)
    {
        for(j = i + 1; j < READ_TIMES; j++)
        {
            if(buf[i] > buf[j])
            {
                temp = buf[i];

                buf[i] = buf[j];

                buf[j] = temp;
            }
        }
    }


    /**************************************************************************
     * 3. 去掉最小1个和最大1个
     *
     * 剩余3个取平均
     **************************************************************************/

    for(
        i = LOST_VAL;
        i < READ_TIMES - LOST_VAL;
        i++
    )
    {
        sum += buf[i];
    }


    temp =
        (uint16_t)(
            sum /
            (READ_TIMES - 2 * LOST_VAL)
        );


    return temp;
}


/*******************************************************************************
 * 读取一次完整 X + Y
 ******************************************************************************/

static uint8_t TP_Read_XY(
    uint16_t *x,
    uint16_t *y
)
{
    uint16_t xtemp;
    uint16_t ytemp;


    if(x == NULL || y == NULL)
    {
        return 0;
    }


    /**************************************************************************
     * 1. 读取X
     **************************************************************************/

    xtemp =
        TP_Read_XOY(
            CMD_RDX
        );


    /**************************************************************************
     * 2. 读取Y
     **************************************************************************/

    ytemp =
        TP_Read_XOY(
            CMD_RDY
        );


    /**************************************************************************
     * 3. 检查ADC是否合法
     **************************************************************************/

    if(!TP_ADC_IsValid(xtemp))
    {
        return 0;
    }


    if(!TP_ADC_IsValid(ytemp))
    {
        return 0;
    }


    /**************************************************************************
     * 4. 只有真正成功以后才更新外部坐标
     **************************************************************************/

    *x = xtemp;

    *y = ytemp;


    return 1;
}


/*******************************************************************************
 * 触摸扫描
 *
 * tp = 1：
 *      返回原始ADC值
 *
 * tp = 0：
 *      使用传统校准参数转换
 ******************************************************************************/

uint8_t BSP_Touch_Scan(uint8_t tp)
{
    static uint8_t press_cnt = 0;
    static uint8_t release_cnt = 0;

    uint16_t new_x;
    uint16_t new_y;

    uint8_t pen_down;

    pen_down =
        (HAL_GPIO_ReadPin(TP_PEN_Port, TP_PEN_Pin)
         == GPIO_PIN_RESET);


    if(pen_down)
    {
        release_cnt = 0;

        if(press_cnt < 3)
        {
            press_cnt++;
        }

        /*
         * 连续至少2次检测到按下，
         * 才正式确认按下
         */
        if(press_cnt >= 2)
        {
            if(TP_Read_XY(&new_x, &new_y))
            {
                if(tp)
                {
                    tp_dev.x[0] = new_x;
                    tp_dev.y[0] = new_y;
                }
                else
                {
                    tp_dev.x[0] =
                        (uint16_t)(
                            tp_dev.xfac * new_x +
                            tp_dev.xoff
                        );

                    tp_dev.y[0] =
                        (uint16_t)(
                            tp_dev.yfac * new_y +
                            tp_dev.yoff
                        );
                }

                if((tp_dev.sta & TP_PRES_DOWN) == 0)
                {
                    tp_dev.sta =
                        TP_PRES_DOWN |
                        TP_CATH_PRES;

                    tp_dev.x[4] = tp_dev.x[0];
                    tp_dev.y[4] = tp_dev.y[0];
                }
                else
                {
                    tp_dev.sta |= TP_PRES_DOWN;
                }
            }

            /*
             * 即使某次ADC失败，
             * 只要PEN还是按下，就继续维持按下状态
             */
            return 1;
        }

        return 0;
    }
    else
    {
        press_cnt = 0;

        if(release_cnt < 3)
        {
            release_cnt++;
        }

        /*
         * 连续3次检测到松开，
         * 才真正告诉上层 RELEASE
         */
        if(release_cnt >= 3)
        {
            tp_dev.sta &= ~TP_PRES_DOWN;

            return 0;
        }

        /*
         * 松开抖动期间继续保持之前状态
         */
        if(tp_dev.sta & TP_PRES_DOWN)
        {
            return 1;
        }

        return 0;
    }
}


/*******************************************************************************
 * 触摸初始化
 ******************************************************************************/

uint8_t BSP_Touch_Init(void)
{
    uint16_t temp_x;
    uint16_t temp_y;


    /**************************************************************************
     * 1. 初始化 DWT
     **************************************************************************/

    TP_DWT_Init();


    /**************************************************************************
     * 2. 初始化 GPIO
     **************************************************************************/

    BSP_Touch_GPIO_Init();


    /**************************************************************************
     * 3. 初始化状态
     **************************************************************************/

    tp_dev.sta = 0;

    tp_dev.x[0] = 0;
    tp_dev.y[0] = 0;

    tp_dev.x[4] = 0;
    tp_dev.y[4] = 0;


    /**************************************************************************
     * 4. 默认校准系数
     *
     * 现在横屏坐标转换由 lv_port_indev.c 完成。
     **************************************************************************/

    tp_dev.xfac =
        1.0f;

    tp_dev.yfac =
        1.0f;

    tp_dev.xoff =
        0;

    tp_dev.yoff =
        0;


    tp_dev.touchtype =
        0;


    /**************************************************************************
     * 5. 预热一次
     *
     * 使用临时变量，
     * 不污染正式坐标。
     **************************************************************************/

    TP_Read_XY(
        &temp_x,
        &temp_y
    );


    return 0;
}


/******************************* 文件结束 ********************************/
