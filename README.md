# STM32F407 物联网环境监测终端（自研 OTA / Bootloader）

基于 **STM32F407ZGT6 + FreeRTOS + LVGL** 的物联网终端，通过 ESP8266 接入 OneNET 云平台，实现温湿度采集上报、云端远程控制、本地触摸界面，以及基于**自研 Bootloader** 的三路 OTA 远程固件升级。

> 本仓库只收录**自研代码**与设计文档，不含 CubeMX/HAL/LVGL 等第三方生成代码与编译产物。
> `app/inc/app_config.h` 中的 WiFi、OneNET 三元组与 Token 均已替换为占位符，使用前请自行填写。

## 技术亮点

- **自研 Bootloader（436 行，约 10.4KB）**：Flash 双区备份、三道 CRC32 校验、中断向量表重定位与 MSP 切换、失败自动回滚与上电自愈，OTA 中途断电不变砖。
- **三路 OTA 汇流式引擎**：串口 / 局域网 HTTP / OneNET 云端三条通道共用一套流式接收，边收边写 W25Q128，无需大 RAM 缓冲；288KB 固件分包升级含人为断电注入零变砖。
- **DMA 循环环形缓冲（16KB）**：定位 460800 高波特率下逐字节中断丢包根因，改造为 DMA 硬件自动填充 + 半满/空闲中断排水，环形队列解耦收发。
- **CCM 内存规划**：分散加载把堆与非 DMA 缓冲规划到 CCM（64KB，仅 CPU 经 D-Bus 可访问），DMA 缓冲保留在主 SRAM，规避 DMA 访问受限存储。
- **FreeRTOS 六任务架构**：采集、上报、GUI 刷新、主业务、OTA 轮询分任务，队列传递采样数据、互斥锁保护共享资源与串口、事件组协调双链路。
- **手工 MQTT 组包**：不依赖模组固件，在 MCU 上拼装 CONNECT/PUBLISH/SUBSCRIBE 报文，实现 5s 周期上报、下行 JSON 控灯与心跳保活。
- **双链路 ESP8266**：CIPMUX 多连接，链路 0 常驻 MQTT、链路 1 专用于 OTA HTTP 下载，事件组协调升级时让路。
- **驱动层自研**：ILI9341（FSMC）、XPT2046（软件 SPI + 消抖）、W25Q128（SPI）、DHT11（单总线微秒时序）。

## 目录结构

```
app/inc, app/src     业务层：唯一配置点、中断分发、MQTT、三路 OTA、LVGL 界面、采集上报
bsp/inc, bsp/src     驱动层：ESP8266、LCD、触摸、SPI Flash、DHT11、调试串口
bootloader/main.c    自研 Bootloader 全部实现（校验 → 搬运 → 跳转）
docs/                代码阅读指南、进度汇总、Flash 分区、DMA 环、MQTT、OTA 全链路、自研文件地图
```

分层约定：**BSP 只与硬件对话、不懂业务；Application 只安排事情、不碰寄存器；Core（未收录）为 CubeMX 生成的地基。**

## 存储布局

| 区域 | 地址 | 容量 | 用途 |
|---|---|---|---|
| Bootloader | `0x08000000` | 32KB | OTA 引导 + 固件搬运 |
| App | `0x08008000` | 864KB | 全部业务 |
| W25Q128 扇区 0 | `0x000000` | 4KB | OTA 标志（magic + size + crc32） |
| W25Q128 扇区 1 起 | `0x001000` | — | 新固件暂存 |

## 构建

Keil MDK（AC5），STM32F407ZGT6，FreeRTOS + LVGL 8。填写 `app/inc/app_config.h` 后分别编译 Bootloader 与 App 两个独立工程。

## 文档

`docs/` 内为逐文件精读笔记与设计复盘，按"总—分—总"组织，记录设计意图与易错点（如为什么用 TIM7 做 HAL 时基、为什么 DMA 缓冲不能放 CCM、CRC32 为何用反射多项式）。
