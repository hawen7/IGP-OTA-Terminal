/**
  * @file    app_config.h
  * @brief   全项目唯一的配置点：功能开关、WiFi 账号、端口、Flash 布局
  */
#ifndef __APP_CONFIG_H
#define __APP_CONFIG_H

#include "main.h"

/* ==================== 功能开关 ==================== */
#define ESP8266_TEST_ENABLE   1     /* 1=上电跑 ESP 相关流程   0=跑 AT 自检 */
#define ESP_MODE_WEB_SERVER   1     /* 1=本地网页服务器(AP)    0=AT 自检 + 手动调试 */
#define DHT11_ENABLE          1     /* 1=读真实 DHT11(PG9)  0=用模拟温湿度(随机游走) */

/* ==================== 模块 AP / 网络参数 ==================== */
#define HTTP_AP_SSID    "YOUR_AP_SSID"          /* 模块自己开的热点（手机连它） */
#define HTTP_AP_PWD     "YOUR_AP_PASSWORD"       /* 模块 AP 密码，至少 8 位（与板上固件保持一致） */
#define HTTP_AP_PORT    8080             /* 网页端口 */

#define ESP_WIFI_SSID   "YOUR_WIFI_SSID"      /* 路由器 2.4G 名称 */
#define ESP_WIFI_PWD    "YOUR_WIFI_PASSWORD"
/* ---- OTA 阶段4：通过 ESP8266 从局域网 HTTP 服务器下载固件 ----
 *  OTA_NET_MODE = 0 : 直连模式。电脑连模块热点(HTTP_AP_SSID)，模块保持 AP，
 *                    用 AT+CWLIF 自动找出电脑 IP，不用路由器、不用改 IP。
 *  OTA_NET_MODE = 1 : 路由器模式。模块当 STA 连 OTA_WIFI_SSID，电脑也连它。
 */
#define OTA_NET_MODE    0

#define OTA_WIFI_SSID   "YOUR_WIFI_SSID"      /* 模式1要连的 2.4G 路由器 */
#define OTA_WIFI_PWD    "YOUR_WIFI_PASSWORD"       /* 路由器密码 */
#define OTA_HTTP_HOST   ""               /* 留空=自动(CWLIF)；也可写死，如 "192.168.4.2"；云OTA填云服务器公网IP */
#define OTA_HTTP_PORT   8000             /* 服务器上 python ota_server.py 的端口 */
#define OTA_HTTP_PATH   "/ota_package.bin"

#define OTA_AUTO_REBOOT 1                /* 1=固件收齐入库后 2 秒自动复位升级（无人值守）；0=等串口发 'R' */

/* ---- OneNET 云平台（MQTT）----
 * 串口发文本 "MQTT" 触发：连路由器 -> 连 OneNET -> 每 5 秒上报属性
 * 物模型需在控制台定义: cnt(int32,只读) led(bool,读写)
 * Token 由设备密钥离线生成（HMAC-MD5），固定填这里即可 */
#define ONENET_HOST   "mqtts.heclouds.com"
#define ONENET_PORT   1883
#define ONENET_PID    "YOUR_PRODUCT_ID"
#define ONENET_DEV    "YOUR_DEVICE_NAME"
#define ONENET_TOKEN  "YOUR_ONENET_TOKEN"

/* ---- OneNET 云端 OTA（HTTP，链路1专用）----
 * 流程: 连路由器 -> 连 iot-api.heclouds.com:80 -> 上报版本 -> 查升级任务 -> 下载固件入库
 * Token 与 MQTT 同一把设备密钥生成，但 OTA 接口限制有效期最多 10 年（到期重算）
 * 控制台: 增值服务->OTA升级->添加升级包(V2.0)->新建升级任务(V1.0 -> V2.0) */
#define OTA_CLOUD_HOST    "iot-api.heclouds.com"
#define OTA_CLOUD_PORT    80
#define OTA_DEV_VERSION   "V1.0"    /* 当前固件版本号；发新版时改成 V2.0 重编译，平台上传对应升级包 */
#define OTA_CLOUD_TOKEN   "YOUR_OTA_CLOUD_TOKEN"

/* ---- 全自动云端 OTA ----
 * 开机自动: 连路由器 -> MQTT 上云(上报/控灯) -> 每隔 OTA_AUTO_CHECK_MS 自动查一次升级任务
 * 平台有任务就直接下载升级，全程不需要串口发指令、不需要连电脑
 * 串口只用于看日志；OTA/MQTT/CLOUD/GETFW/R 命令仍然保留可用 */
#define AUTO_START_MQTT     1            /* 1=开机自动上云（不再等串口发 MQTT） */
#define MQTT_RETRY_MS       20000UL      /* 上云失败后每隔多久重试一次 */
#define OTA_AUTO_CHECK      1            /* 1=在线状态下周期自动查升级任务 */
/* 双链路架构下自动检查不再断开 MQTT（OTA 走链路1，MQTT 常驻链路0）。
 * 周期默认 60 秒；想立即查可按 GUI"检查更新"。 */
#define OTA_AUTO_CHECK_MS   60000UL      /* 自动查任务周期(毫秒) */

#define GUI_LOGIN_ENABLE    0            /* 1=开机需 PIN 登录(123456)；0=免登录直接进监控页(测试方便) */

#define ESP_TCP_HOST    "www.baidu.com"  /* TCP 自检目标 */
#define ESP_TCP_PORT    80

#endif /* __APP_CONFIG_H */
