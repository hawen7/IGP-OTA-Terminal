/* USER CODE BEGIN Header */
/*  ============================================================
 *  Bootloader —— STM32F407ZGT6 OTA 引导程序（阶段1：本地 IAP）
 *
 *  片内 Flash 分区（F407ZGT6 共 1MB）:
 *    sector 0~1   0x08000000 ~ 0x08007FFF   Bootloader（本程序，32KB）
 *    sector 2~10  0x08008000 ~ 0x080DFFFF   App（业务程序，864KB）
 *    sector 11    0x080E0000 ~ 0x080FFFFF   保留
 *
 *  W25Q128（16MB 外部 Flash）布局:
 *    扇区 0        0x000000  升级标志区: [0..3]=magic [4..7]=固件大小 [8..11]=CRC32
 *    扇区 1 起     0x001000  新固件数据（由 App 写入）
 *
 *  升级流程:
 *    App 通过 ESP8266/串口 把新固件写入 W25Q128 并设置标志 → 软件复位
 *    → Bootloader 读标志 → CRC 校验固件 → 擦 App 区 → 搬运 → 清标志 → 跳转
 *    （校验失败则保留旧 App，不会变砖）
 *
 *  注意: 本文件字符串全部用 ASCII（Keil AC5 按 GBK 解析 UTF-8 中文会出错），
 *        中文只出现在块注释里。
 *  ============================================================ */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "spi.h"
#include "usart.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
/* USER CODE END Includes */

/* Private define ------------------------------------------------------------*/
/* ========================= 分区常量 ========================= */
#define APP_START_ADDR    0x08008000UL
#define APP_MAX_SIZE      0x000D8000UL    /* App 区最大 864KB (sector 2~10) */
#define APP_FIRST_SECTOR  FLASH_SECTOR_2
#define APP_LAST_SECTOR   FLASH_SECTOR_10

#define OTA_MAGIC         0x3141544FUL    /* "OTA1" 小端 */
#define OTA_FLAG_ADDR     0x00000000UL    /* W25Q128 扇区 0 */
#define OTA_FW_ADDR       0x00001000UL    /* W25Q128 扇区 1 起放固件 */

/* ========================= W25Q128 命令 ========================= */
#define W25Q_CMD_JEDEC    0x9F
#define W25Q_CMD_READ     0x03
#define W25Q_CMD_WREN     0x06
#define W25Q_CMD_RDSR1    0x05
#define W25Q_CMD_SE4K     0x20            /* 擦 4KB 扇区 */

#define W25Q_ID_W25Q128   0xEF4018UL

#define BL_BUF_SIZE       4096            /* 搬运用 4KB 缓冲 */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN PV */
static uint8_t bl_buf[BL_BUF_SIZE];
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);

/* ========================= 调试串口 ========================= */
int fputc(int ch, FILE *f)
{
    uint8_t c = (uint8_t)ch;
    HAL_UART_Transmit(&huart1, &c, 1, 20);
    return ch;
}

/* ========================= W25Q128 底层 ========================= */
static void w25q_cs_low(void)  { HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET); }
static void w25q_cs_high(void) { HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET); }

static uint8_t w25q_xfer(uint8_t d)
{
    uint8_t r = 0;
    HAL_SPI_TransmitReceive(&hspi1, &d, &r, 1, 100);
    return r;
}

static uint32_t w25q_read_id(void)
{
    uint32_t id = 0;
    w25q_cs_low();
    w25q_xfer(W25Q_CMD_JEDEC);
    id  = (uint32_t)w25q_xfer(0xFF) << 16;
    id |= (uint32_t)w25q_xfer(0xFF) << 8;
    id |= (uint32_t)w25q_xfer(0xFF);
    w25q_cs_high();
    return id;
}

static void w25q_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    uint32_t i;
    w25q_cs_low();
    w25q_xfer(W25Q_CMD_READ);
    w25q_xfer((uint8_t)(addr >> 16));
    w25q_xfer((uint8_t)(addr >> 8));
    w25q_xfer((uint8_t)addr);
    for (i = 0; i < len; i++) {
        buf[i] = w25q_xfer(0xFF);
    }
    w25q_cs_high();
}

static void w25q_wait_ready(void)
{
    uint8_t sr;
    w25q_cs_low();
    w25q_xfer(W25Q_CMD_RDSR1);
    do {
        sr = w25q_xfer(0xFF);
    } while (sr & 0x01);                    /* BUSY 位 */
    w25q_cs_high();
}

static void w25q_erase_sector(uint32_t addr)
{
    w25q_wait_ready();
    w25q_cs_low();
    w25q_xfer(W25Q_CMD_WREN);
    w25q_cs_high();

    w25q_cs_low();
    w25q_xfer(W25Q_CMD_SE4K);
    w25q_xfer((uint8_t)(addr >> 16));
    w25q_xfer((uint8_t)(addr >> 8));
    w25q_xfer((uint8_t)addr);
    w25q_cs_high();

    w25q_wait_ready();
}

/* ========================= CRC32 (标准 zip 算法) ========================= */
static uint32_t crc32_byte(uint32_t crc, uint8_t d)
{
    crc ^= d;
    for (int i = 0; i < 8; i++) {
        crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
    }
    return crc;
}

/* 分块读 W25Q128 并计算 CRC32，避免占用大块 RAM */
static uint32_t w25q_crc32(uint32_t addr, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFUL;
    uint32_t left = len;
    while (left > 0) {
        uint32_t n = (left > BL_BUF_SIZE) ? BL_BUF_SIZE : left;
        w25q_read(addr, bl_buf, n);
        for (uint32_t i = 0; i < n; i++) {
            crc = crc32_byte(crc, bl_buf[i]);
        }
        addr += n;
        left -= n;
    }
    return crc ^ 0xFFFFFFFFUL;
}

/* ========================= 片内 Flash 操作 ========================= */
static int flash_erase_app(void)
{
    FLASH_EraseInitTypeDef ei;
    uint32_t err = 0;

    HAL_FLASH_Unlock();
    for (uint32_t sec = APP_FIRST_SECTOR; sec <= APP_LAST_SECTOR; sec++) {
        ei.TypeErase    = FLASH_TYPEERASE_SECTORS;
        ei.Sector       = sec;
        ei.NbSectors    = 1;
        ei.VoltageRange = FLASH_VOLTAGE_RANGE_3;    /* 3.3V 供电, 按 word 编程 */
        if (HAL_FLASHEx_Erase(&ei, &err) != HAL_OK) {
            printf("  erase sector %u FAIL (err=%u)\r\n", (unsigned)sec, (unsigned)err);
            HAL_FLASH_Lock();
            return -1;
        }
        HAL_GPIO_TogglePin(LED1_GPIO_Port, LED1_Pin);   /* 每擦一个扇区闪一下 */
    }
    HAL_FLASH_Lock();
    return 0;
}

static int flash_write_app(uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t word;
    uint32_t i = 0;

    if (len % 4 != 0) {
        return -1;                              /* 按约定固件按 4 字节对齐 */
    }
    HAL_FLASH_Unlock();
    while (i < len) {
        memcpy(&word, data + i, 4);
        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, addr + i, word) != HAL_OK) {
            printf("  program @0x%08lX FAIL\r\n", (unsigned long)(addr + i));
            HAL_FLASH_Lock();
            return -1;
        }
        i += 4;
    }
    HAL_FLASH_Lock();
    return 0;
}

/* ========================= 升级执行 ========================= */
static int do_upgrade(void)
{
    uint8_t  hdr[12];
    uint32_t fw_size, fw_crc, calc, addr, left;
    uint32_t tick_start;

    w25q_read(OTA_FLAG_ADDR, hdr, 12);
    memcpy(&fw_size, hdr + 4, 4);
    memcpy(&fw_crc,  hdr + 8, 4);

    printf("  magic = 0x%08lX, size = %lu bytes, crc = 0x%08lX\r\n",
           (unsigned long)OTA_MAGIC, fw_size, fw_crc);

    if (fw_size == 0UL || fw_size > APP_MAX_SIZE || (fw_size & 3UL)) {
        printf("  [ABORT] invalid firmware size\r\n");
        return -1;
    }

    /* 第 1 步: 校验 W25Q128 里的固件（不通过就不动 App 区, 旧程序照常跑） */
    printf("  [1/4] verifying firmware CRC ...\r\n");
    calc = w25q_crc32(OTA_FW_ADDR, fw_size);
    if (calc != fw_crc) {
        printf("  [ABORT] CRC mismatch (calc=0x%08lX) - keep old App\r\n", calc);
        return -1;
    }
    printf("  -> CRC OK\r\n");

    /* 第 2 步: 擦除 App 区 (sector 2~10, 约 1~2 秒/扇区) */
    printf("  [2/4] erasing App area (sector 2..10) ...\r\n");
    tick_start = HAL_GetTick();
    if (flash_erase_app() != 0) {
        return -1;
    }
    printf("  -> erased in %lu ms\r\n", HAL_GetTick() - tick_start);

    /* 第 3 步: 搬运固件 4KB/块 */
    printf("  [3/4] copying firmware to 0x%08lX ...\r\n", APP_START_ADDR);
    addr = APP_START_ADDR;
    left = fw_size;
    while (left > 0) {
        uint32_t n = (left > BL_BUF_SIZE) ? BL_BUF_SIZE : left;
        w25q_read(OTA_FW_ADDR + (addr - APP_START_ADDR), bl_buf, n);
        if (flash_write_app(addr, bl_buf, n) != 0) {
            return -1;
        }
        addr += n;
        left -= n;
        HAL_GPIO_TogglePin(LED1_GPIO_Port, LED1_Pin);
    }
    printf("  -> copied %lu bytes\r\n", fw_size);

    /* 第 4 步: 读回片内 Flash 再校验一次 */
    printf("  [4/4] verifying written App ...\r\n");
    {
        uint32_t crc = 0xFFFFFFFFUL;
        for (uint32_t off = 0; off < fw_size; off++) {
            crc = crc32_byte(crc, *(volatile uint8_t *)(APP_START_ADDR + off));
        }
        crc ^= 0xFFFFFFFFUL;
        if (crc != fw_crc) {
            printf("  [ERROR] verify FAILED (0x%08lX) - flag NOT cleared\r\n", crc);
            return -1;
        }
    }
    printf("  -> verify OK, clearing flag\r\n");

    /* 清除 W25Q128 里的升级标志（擦掉扇区 0 即可, magic 变 0xFFFFFFFF） */
    w25q_erase_sector(OTA_FLAG_ADDR);
    return 0;
}

/* ========================= 跳转 App ========================= */
static void jump_to_app(void)
{
    uint32_t app_sp = *(volatile uint32_t *)APP_START_ADDR;
    uint32_t app_pc = *(volatile uint32_t *)(APP_START_ADDR + 4);

    /* 栈顶指针必须落在主 SRAM 区, 否则视为没有合法 App */
    if ((app_sp & 0xFF000000UL) != 0x20000000UL) {
        printf("\r\n[BOOT] no valid App at 0x%08lX (SP=0x%08lX), halt here\r\n",
               (unsigned long)APP_START_ADDR, app_sp);
        while (1) {                             /* LED 慢闪表示卡在 Bootloader */
            HAL_GPIO_TogglePin(LED1_GPIO_Port, LED1_Pin);
            HAL_Delay(500);
        }
    }

    printf("[BOOT] jumping to App @0x%08lX ...\r\n\r\n", (unsigned long)app_pc);
    HAL_Delay(20);                              /* 等最后一行打印发完 */

    __disable_irq();
    HAL_DeInit();
    SysTick->CTRL = 0;
    SysTick->LOAD = 0;
    SysTick->VAL  = 0;

    SCB->VTOR = APP_START_ADDR;                 /* 关键: 中断向量表指向 App */
    __set_MSP(app_sp);                          /* 重设主栈指针 */
    __enable_irq();
    ((void (*)(void))app_pc)();                 /* 跳! 不会回来 */

    while (1) { }
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{
    /* USER CODE BEGIN 1 */
    uint8_t hdr[4];
    uint32_t id;
    uint32_t magic;
    /* USER CODE END 1 */

    /* MCU Configuration--------------------------------------------------------*/

    /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
    HAL_Init();

    /* Configure the system clock */
    SystemClock_Config();

    /* Initialize all configured peripherals */
    MX_GPIO_Init();
    MX_SPI1_Init();
    MX_USART1_UART_Init();
    /* USER CODE BEGIN 2 */
    printf("\r\n\r\n============================================\r\n");
    printf("  Bootloader  v1.0  (built " __DATE__ " " __TIME__ ")\r\n");
    printf("  App area: 0x%08lX, flag @W25Q128 sector 0\r\n",
           (unsigned long)APP_START_ADDR);
    printf("============================================\r\n");

    /* 开机 LED 快闪 3 下: 说明 Bootloader 活着 */
    for (int i = 0; i < 6; i++) {
        HAL_GPIO_TogglePin(LED1_GPIO_Port, LED1_Pin);
        HAL_Delay(80);
    }
    HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin, GPIO_PIN_RESET);

    /* 检查外部 Flash 是否在线 */
    id = w25q_read_id();
    printf("W25Q JEDEC ID = 0x%06lX %s\r\n", (unsigned long)id,
           (id == W25Q_ID_W25Q128) ? "(W25Q128 OK)" : "(UNKNOWN chip!)");

    /* 读升级标志 */
    w25q_read(OTA_FLAG_ADDR, hdr, 4);
    memcpy(&magic, hdr, 4);

    if (magic == OTA_MAGIC) {
        printf("\r\n[BOOT] OTA flag found, starting upgrade ...\r\n");
        if (do_upgrade() == 0) {
            printf("[BOOT] upgrade DONE.\r\n");
        } else {
            printf("[BOOT] upgrade aborted, booting old App anyway.\r\n");
        }
    } else {
        printf("\r\n[BOOT] no OTA flag (magic=0x%08lX), normal boot.\r\n",
               (unsigned long)magic);
    }

    jump_to_app();
    /* USER CODE END 2 */


    /* Infinite loop */
    /* USER CODE BEGIN WHILE */
    while (1)
    {
        /* USER CODE END WHILE */

        /* USER CODE BEGIN 3 */
    }
    /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration (168MHz, 与 App 工程一致)
  * @retval None
  */
void SystemClock_Config(void)
{
    RCC_OscInitTypeDef RCC_OscInitStruct = {0};
    RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

    RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    RCC_OscInitStruct.HSEState = RCC_HSE_ON;
    RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
    RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
    RCC_OscInitStruct.PLL.PLLM = 8;
    RCC_OscInitStruct.PLL.PLLN = 336;
    RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
    RCC_OscInitStruct.PLL.PLLQ = 4;
    if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK) {
        Error_Handler();
    }

    RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK
                                | RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
    RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV4;
    RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV2;

    if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_5) != HAL_OK) {
        Error_Handler();
    }
}

/**
  * @brief This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
    __disable_irq();
    while (1) { }
}
