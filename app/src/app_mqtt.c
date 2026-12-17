/**
  * @file    app_mqtt.c
  * @brief   OneNET 云平台 MQTT 客户端（新版 OneNET Studio / MQTT 物联网套件）
  *
  *  用法：
  *    1. OneNET 控制台建好产品(MQTT)和设备，物模型定义两个属性：
  *         cnt : int32   只读（演示用计数器，以后换成真实传感器值）
  *         led : bool    读写（云端可下发控制板上 LED）
  *    2. app_config.h 里填 ONENET_PID / ONENET_DEV / ONENET_TOKEN
  *    3. 板子跑起来后，串口助手发文本 "MQTT" （勾"发送新行"）
  *
  *  MQTT 报文最小实现（够用即可）：
  *    CONNECT / CONNACK / PUBLISH(QoS0) / SUBSCRIBE(QoS0) / SUBACK / PINGREQ / PINGRESP
  *    QoS0 不需要 PUBACK，报文结构最简单，OneNET 物模型上报支持 QoS0。
  *
  *  注意：所有字符串常量必须是纯 ASCII（Keil AC5 按 GBK 解析）
  */
#include "app_mqtt.h"
#include "app_config.h"
#include "app_led.h"
#include "app_sensor.h"   /* 阶段2：上报温湿度（从队列消费端取最新值） */
#include "cmsis_os.h"
#include "app_ota.h"        /* app_ota_poll()：MQTT 循环里 OTA/自动复位仍然可用 */
extern volatile uint8_t ota_manual_req;   /* GUI"检查更新"按钮请求（app_ota.c 定义） */
#include "bsp_esp8266.h"
#include "bsp_uart_debug.h"   /* app_printf 原型（printf 宏指向它） */
#include <stdio.h>
#include <string.h>

/* 多任务环境：printf 走整句加锁版本，防止输出穿插 */
#define printf app_printf

/* ---------------- 配置 ---------------- */
#define MQTT_KEEPALIVE_S    60          /* MQTT 心跳周期(秒)，协议要求一半时间内发 PINGREQ */
#define PUB_PERIOD_MS       5000        /* 每 5 秒上报一次属性 */
#define PING_PERIOD_MS      30000       /* 每 30 秒发一次 PINGREQ */

/* x10 整数转 "25.3" 形式的 JSON 数字字符串（microLIB 不支持 %f，用整数拼） */
static void fmt_x10(char *buf, int bufsize, int32_t v)
{
    if (v < 0) snprintf(buf, bufsize, "-%d.%d", (int)(-v / 10), (int)(-v % 10));
    else       snprintf(buf, bufsize, "%d.%d",  (int)(v / 10),  (int)(v % 10));
}

/* ---------------- 命令匹配 ---------------- */
static volatile uint8_t mqtt_req = 0;   /* 1=串口收到 "MQTT"，poll 里启动 */
static volatile uint8_t scan_req = 0;   /* 1=串口收到 "SCAN"，poll 里扫热点 */
static volatile uint8_t mqtt_active = 0;/* 1=MQTT 在线循环正在运行 */
static uint8_t mqtt_match = 0;

uint8_t app_mqtt_is_active(void) { return mqtt_active; }
void    app_mqtt_autostart(void) { mqtt_req = 1; }

/* ---- GUI 数据接口（阶段4）：guiTask 只读这些小变量，无锁安全 ---- */
static volatile uint8_t  mqtt_online = 0;   /* 1=CONNACK 收到，OneNET 显示在线 */
static volatile uint8_t  mqtt_pub_now = 0;  /* GUI"上报数据"按钮 -> 立即发布一次 */
uint8_t app_mqtt_online(void)  { return mqtt_online; }
void    app_mqtt_pub_now(void) { mqtt_pub_now = 1; }

static volatile uint32_t s_pub_cnt = 0;     /* 累计上报次数（GUI 显示用） */
uint32_t app_mqtt_pub_count(void) { return s_pub_cnt; }

void app_mqtt_on_rx(uint8_t b)
{
    static const char cmd[4] = { 'M', 'Q', 'T', 'T' };

    if (b == (uint8_t)cmd[mqtt_match]) {
        mqtt_match++;
        if (mqtt_match >= 4) {
            mqtt_match = 0;
            mqtt_req = 1;               /* 中断里只置标志 */
        }
    } else {
        mqtt_match = (b == (uint8_t)cmd[0]) ? 1 : 0;
    }

    /* SCAN 命令：让模块列出周围可见的热点（排查"搜不到路由器"） */
    {
        static const char sc[4] = { 'S', 'C', 'A', 'N' };
        static uint8_t sc_match = 0;

        if (b == (uint8_t)sc[sc_match]) {
            sc_match++;
            if (sc_match >= 4) {
                sc_match = 0;
                scan_req = 1;
            }
        } else {
            sc_match = (b == (uint8_t)sc[0]) ? 1 : 0;
        }
    }
}

void app_mqtt_poll(void)
{
    if (mqtt_req) {
        mqtt_req = 0;
        app_mqtt_run();
    }
    if (scan_req) {
        scan_req = 0;
        printf("\r\n===== WIFI SCAN (2.4G visible APs) =====\r\n");
        ESP8266_RunCmd("scan ap", "AT+CWLAP", "OK", 15000);
        printf("===== check list above: is your AP there? RSSI value? =====\r\n");
    }
}

/* ---------------- MQTT 报文构造 ---------------- */
static uint8_t  pkt[600];               /* 当前要发的报文 */

/* 剩余长度变长编码（MQTT 规范），返回写入字节数 */
static uint16_t mqtt_remlen(uint8_t *p, uint32_t len)
{
    uint16_t i = 0;
    do {
        uint8_t d = (uint8_t)(len % 128);
        len /= 128;
        if (len > 0) d |= 0x80;
        p[i++] = d;
    } while (len > 0);
    return i;
}

/* 往 body 里写一个 UTF-8 字符串（2字节长度 + 内容），返回新长度 */
static uint16_t mqtt_put_str(uint8_t *body, uint16_t bl, const char *s)
{
    uint16_t len = (uint16_t)strlen(s);
    body[bl++] = (uint8_t)(len >> 8);
    body[bl++] = (uint8_t)(len & 0xFF);
    memcpy(&body[bl], s, len);
    return (uint16_t)(bl + len);
}

/* CONNECT：clientId=设备名, username=产品ID, password=Token */
static uint16_t mqtt_build_connect(void)
{
    static uint8_t body[420];           /* token 约 150 字节，够用 */
    uint16_t bl = 0;
    uint16_t n;

    body[bl++] = 0x00; body[bl++] = 0x04;
    body[bl++] = 'M';  body[bl++] = 'Q'; body[bl++] = 'T'; body[bl++] = 'T';
    body[bl++] = 0x04;                  /* protocol level 4 (MQTT 3.1.1) */
    body[bl++] = 0xC2;                  /* flags: clean session | username | password（0x02 会没带三元组被 OneNET 拒绝） */
    body[bl++] = (uint8_t)(MQTT_KEEPALIVE_S >> 8);
    body[bl++] = (uint8_t)(MQTT_KEEPALIVE_S & 0xFF);

    bl = mqtt_put_str(body, bl, ONENET_DEV);    /* clientID  */
    bl = mqtt_put_str(body, bl, ONENET_PID);    /* username  */
    bl = mqtt_put_str(body, bl, ONENET_TOKEN);  /* password  */

    pkt[0] = 0x10;                      /* CONNECT */
    n = mqtt_remlen(&pkt[1], bl);
    memcpy(&pkt[1 + n], body, bl);
    return (uint16_t)(1 + n + bl);
}

/* PUBLISH QoS0 到指定主题 */
static uint16_t mqtt_build_publish(const char *topic, const char *payload)
{
    uint16_t tl = (uint16_t)strlen(topic);
    uint16_t pl = (uint16_t)strlen(payload);
    uint16_t bl, n;

    pkt[0] = 0x30;                      /* PUBLISH, QoS0 */
    bl = (uint16_t)(2 + tl + pl);
    n = mqtt_remlen(&pkt[1], bl);
    bl = (uint16_t)(1 + n);
    pkt[bl++] = (uint8_t)(tl >> 8);
    pkt[bl++] = (uint8_t)(tl & 0xFF);
    memcpy(&pkt[bl], topic, tl);  bl += tl;
    memcpy(&pkt[bl], payload, pl); bl += pl;
    return bl;
}

/* SUBSCRIBE QoS0（报文ID 固定 0x0001） */
static uint16_t mqtt_build_subscribe(const char *topic)
{
    uint16_t tl = (uint16_t)strlen(topic);
    uint16_t bl, n;

    pkt[0] = 0x82;                      /* SUBSCRIBE */
    bl = (uint16_t)(2 + 2 + tl + 1);    /* pktid + topic len + topic + qos */
    n = mqtt_remlen(&pkt[1], bl);
    bl = (uint16_t)(1 + n);
    pkt[bl++] = 0x00; pkt[bl++] = 0x01; /* packet id */
    pkt[bl++] = (uint8_t)(tl >> 8);
    pkt[bl++] = (uint8_t)(tl & 0xFF);
    memcpy(&pkt[bl], topic, tl);  bl += tl;
    pkt[bl++] = 0x00;                   /* 要求 QoS0 */
    return bl;
}

/* ---------------- 收发 ---------------- */
static int mqtt_send_pkt(uint16_t len, const char *title)
{
    char cmd[24];

    /* 保全再清缓冲：刚到的云端 set 命令搬进 stash，主循环下一圈取走处理，
     * 不会再出现"回上一条回执时把下一条命令擦掉"的丢包 */
    ESP8266_StashRx();
    snprintf(cmd, sizeof(cmd), "AT+CIPSEND=%d,%d", ESP_LINK_MQTT, (int)len);
    printf("[%s] AT+CIPSEND=%d\r\n", title, (int)len);
    ESP8266_Send(cmd);
    if (ESP8266_WaitKeyword(">", 3000) != 1) {
        printf("   -> no '>' prompt\r\n");
        return 0;
    }
    ESP8266_SendRaw(pkt, len);
    if (ESP8266_WaitKeyword("SEND OK", 5000) != 1) {
        printf("   -> SEND FAIL / timeout\r\n");
        return 0;
    }
    return 1;
}

/* 等 +IPD 里出现指定二进制报文头（CONNACK/SUBACK/PINGRESP 等） */
static int mqtt_wait_reply(const uint8_t *pat, uint16_t plen, uint32_t tmo, const char *name)
{
    uint32_t start = HAL_GetTick();

    while (HAL_GetTick() - start < tmo)
    {
        uint16_t n;
        uint16_t i;

        ESP8266_PollRx();               /* v3: DMA 环 -> esp_rx_buf */
        n = esp_rx_len;
        if (n >= plen)
        {
            for (i = 0; i + plen <= n; i++)
            {
                if (memcmp(&esp_rx_buf[i], pat, plen) == 0)
                {
                    printf("   -> %s received\r\n", name);
                    return 1;
                }
            }
        }
        if (strstr(esp_rx_buf, "CLOSED") != NULL) {
            printf("   -> connection CLOSED by server (check token/pid/dev)\r\n");
            return 0;
        }
        osDelay(5);   /* RTOS: 让出 CPU */
    }
    printf("   -> no %s (timeout)\r\n", name);
    return 0;
}

/* 把 esp 缓冲里的 JSON 部分打印出来（跳过二进制头，串口上好看） */
static void mqtt_print_json(const char *s)
{
    const char *p = strchr(s, '{');
    if (p != NULL) printf("   cloud: %s\r\n", p);
}

/* ---------- 下行重组：TCP 会把 JSON 劈成多片，必须攒齐完整对象再执行 ----------
 * 实测故障：{"id":"103","ver 先到就回复并丢值，后半截 {"led":false}} 后到又被
 * 当新命令执行 -> 一条命令执行两次/错位。策略：
 *  1) 每圈把串口收到的原始数据追加进重组缓冲
 *  2) 逐个提取"括号配平"的完整 JSON 对象交给 mqtt_handle_downlink
 *  3) 配不齐的尾巴留在缓冲里等下一段；超过 DL_STALE_MS 没等到就丢弃 */
#define DL_STALE_MS  4000UL
static void mqtt_handle_downlink(const char *s);    /* 前置声明：dl_process 会调用 */
static char     dl_acc[512];
static uint16_t dl_len = 0;
static uint32_t dl_first_tick = 0;

/* 返回 s[0..max) 起始处第一个括号配平 JSON 对象的长度；未配平返回 0
 * （考虑字符串内花括号；注意：必须是二进制安全——MQTT 报文头里有 0x00 字节，
 *   旧版用 strchr/NUL 结尾判断，一条完整的 +IPD 会在 0x00 处被截断，
 *   导致整条 set 命令被当垃圾丢弃 -> 平台 10411 设备响应超时） */
static uint16_t json_complete_len(const char *s, uint16_t max)
{
    int depth = 0, in_str = 0;
    for (uint16_t i = 0; i < max; i++)
    {
        char c = s[i];
        if (in_str)
        {
            if (c == '\\') { i++; continue; }   /* 跳过转义字符 */
            if (c == '"') in_str = 0;
        }
        else
        {
            if (c == '"')      in_str = 1;
            else if (c == '{') depth++;
            else if (c == '}')
            {
                depth--;
                if (depth == 0) return (uint16_t)(i + 1);
            }
        }
    }
    return 0;
}

/* 处理重组缓冲：提取所有完整 JSON 对象执行，保留残包尾巴 */
static void dl_process(const char *chunk, uint16_t n)
{
    uint32_t now = HAL_GetTick();

    /* 残包超时：后半截丢了（可能被发送窗口清掉），丢弃防止污染后续数据 */
    if (dl_len > 0 && now - dl_first_tick > DL_STALE_MS)
    {
        printf("   [rx] drop stale fragment (%u bytes)\r\n", (unsigned)dl_len);
        dl_len = 0;
    }

    if (dl_len + n >= sizeof(dl_acc))       /* 溢出保护：整体重来 */
        dl_len = 0;
    memcpy(&dl_acc[dl_len], chunk, n);
    dl_len += n;
    dl_acc[dl_len] = '\0';
    if (dl_len == n) dl_first_tick = now;

    for (;;)
    {
        char *b = memchr(dl_acc, '{', dl_len);      /* 二进制安全：报文头里的 0x00 不能截断搜索 */
        if (b == NULL) { dl_len = 0; break; }   /* 没有任何 JSON（AT 噪音/二进制头），丢弃 */

        uint16_t obj = json_complete_len(b, (uint16_t)(dl_len - (uint16_t)(b - dl_acc)));
        if (obj == 0)                            /* 尾巴不完整，留着等下一段 */
        {
            uint16_t off = (uint16_t)(b - dl_acc);
            if (off > 0) { memmove(dl_acc, b, dl_len - off); dl_len -= off; dl_acc[dl_len] = '\0'; }
            break;
        }

        {
            char objbuf[320];
            uint16_t off = (uint16_t)(b - dl_acc);
            uint16_t consumed = off + obj;
            if (obj < sizeof(objbuf))
            {
                memcpy(objbuf, b, obj);
                objbuf[obj] = '\0';
                mqtt_handle_downlink(objbuf);
            }
            memmove(dl_acc, dl_acc + consumed, dl_len - consumed);
            dl_len -= consumed;
            dl_acc[dl_len] = '\0';
        }
    }
}

/* 处理云端下发的一包数据：找物模型 set 命令 */
static void mqtt_handle_downlink(const char *s)
{
    const char *p;
    const char *brace = strchr(s, '{');
    char idbuf[24] = "0";

    mqtt_print_json(s);
    if (brace == NULL) return;

    /* 记下下发命令的 id：回执必须带同样的 id，平台才能把命令"关单" */
    p = strstr(brace, "\"id\"");
    if (p != NULL)
    {
        const char *q = strchr(p + 4, ':');
        int i = 0;
        while (q != NULL && (*q == ':' || *q == ' ' || *q == '"')) q++;
        while (q != NULL && q[i] != '\0' && q[i] != '"' && q[i] != ',' && q[i] != '}'
               && i < (int)sizeof(idbuf) - 1) {
            idbuf[i] = q[i];
            i++;
        }
        idbuf[i] = '\0';
    }

    /* 物模型 set: {"id":"x","version":"1.0","params":{"led":true}} */
    p = strstr(brace, "\"led\"");
    if (p != NULL)
    {
        const char *v = strchr(p, ':');
        while (v != NULL && (*v == ':' || *v == ' ')) v++;
        if (v != NULL && (*v == 't' || *v == '1'))
        {
            app_led_set(1);
            printf("   [cloud] LED -> ON\r\n");
        }
        else
        {
            app_led_set(0);
            printf("   [cloud] LED -> OFF\r\n");
        }
    }

    /* 回 set_reply：不回的话 OneNET 在线调试会一直等到"超时" */
    {
        char topic[96];
        char reply[64];
        snprintf(topic, sizeof(topic), "$sys/%s/%s/thing/property/set_reply",
                 ONENET_PID, ONENET_DEV);
        snprintf(reply, sizeof(reply),
                 "{\"id\":\"%s\",\"code\":200,\"msg\":\"success\"}", idbuf);
        {
            uint16_t len = mqtt_build_publish(topic, reply);
            mqtt_send_pkt(len, "set_reply");
            printf("   [cloud] set_reply sent (id=%s)\r\n", idbuf);
        }
    }
}

/* ---------------- 连接建立（初次上云和 OTA 检查后重连共用） ---------------- */
static const uint8_t CONNACK[4]  = { 0x20, 0x02, 0x00, 0x00 };
static const uint8_t SUBACK[1]   = { 0x90 };
static const uint8_t PINGRESP[2] = { 0xD0, 0x00 };

/* 连接建立：退 AP -> STA 连路由器 -> TCP 连 OneNET -> MQTT CONNECT -> SUBSCRIBE
 * 返回 1 = 在线可上报；0 = 某步失败（串口日志里有原因） */
static uint8_t wifi_is_joined(void)
{
    /* AT+CIFSR 报出 STAIP 且 IP 非 0.0.0.0 = 已关联路由器（TCP 断开不影响 WiFi），免重新入网。
     * 注意：刚从 AP 模式切到 STA 还没入网时也会回 STAIP，但 IP 是 0.0.0.0，必须照常入网 */
    if (!ESP8266_RunCmd("check ip", "AT+CIFSR", "STAIP", 2000)) return 0;
    if (strstr(esp_rx_buf, "STAIP,\"0.0.0.0\"") != NULL) return 0;
    return 1;
}

static uint8_t mqtt_connect(void)
{
    char topic[96];
    char cmd[96];

    /* 0) 退出 AP 网页服务器（模块只允许一个 server）；多连接模式全程 CIPMUX=1 */
    if (esp_ap_server_open) {
        ESP8266_RunCmd("close server", "AT+CIPSERVER=0", "OK", 1500);
        esp_ap_server_open = 0;
    }
    ESP8266_RunCmd("multi link",   "AT+CIPMUX=1",    "OK", 2000);
    ESP8266_SpeedUp();   /* 链路提速：OTA 下载直接受益（模块不支持会自动回 115200） */
    if (ESP8266_RunCmd("station mode", "AT+CWMODE=1", "OK", 2000) != 1) {
        printf(">>> switch to STA failed, abort.\r\n");
        return 0;
    }
    if (!wifi_is_joined()) {
        snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", ESP_WIFI_SSID, ESP_WIFI_PWD);
        if (ESP8266_RunCmd("join ap", cmd, "OK", 25000) != 1) {
            printf(">>> join AP failed. +CWJAP:<err>  err=1 timeout  err=2 bad pwd  err=3 no such AP\r\n");
            printf("    send 'SCAN' on uart to list nearby 2.4G APs, then check ESP_WIFI_SSID\r\n");
            return 0;
        }
    }   /* 已入网则跳过 CWJAP（重新关联要 3-6s，是 OTA 检查掉线窗口的大头） */
    ESP8266_RunCmd("local ip", "AT+CIFSR", "OK", 2000);

    /* 1) TCP 连 OneNET（链路 0，常驻；OTA 以后走链路 1，互不干扰） */
    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=%d,\"TCP\",\"%s\",%d", ESP_LINK_MQTT, ONENET_HOST, ONENET_PORT);
    if (ESP8266_RunCmd("tcp connect", cmd, "OK", 15000) != 1) {
        printf(">>> connect to %s:%d failed\r\n", ONENET_HOST, ONENET_PORT);
        return 0;
    }

    /* 2) MQTT CONNECT —— 成功即设备激活 */
    {
        uint16_t len = mqtt_build_connect();
        if (!mqtt_send_pkt(len, "mqtt connect")) return 0;
        if (!mqtt_wait_reply(CONNACK, 4, 8000, "CONNACK")) {
            printf(">>> MQTT connect failed. Check:\r\n");
            printf("    1. ONENET_PID / ONENET_DEV / ONENET_TOKEN 三元组是否与平台一致\r\n");
            printf("    2. Token 是否用当前产品密钥生成\r\n");
            ESP8266_RunCmd("tcp close", "AT+CIPCLOSE=0", "OK", 2000);
            mqtt_online = 0;
            return 0;
        }
        printf(">>> DEVICE ONLINE (activated on OneNET)\r\n");
        mqtt_online = 1;
    }

    /* 3) 订阅属性设置主题（云端可以下发控制 LED） */
    snprintf(topic, sizeof(topic), "$sys/%s/%s/thing/property/set", ONENET_PID, ONENET_DEV);
    {
        uint16_t len = mqtt_build_subscribe(topic);
        mqtt_send_pkt(len, "subscribe set");
        if (!mqtt_wait_reply(SUBACK, 1, 4000, "SUBACK"))
            printf(">>> subscribe failed, cloud control disabled (upload still works)\r\n");
    }
    return 1;
}

/* ---------------- 主流程 ---------------- */
void app_mqtt_run(void)
{
    static char in[ESP_RX_BUF_SIZE];
    char topic[96];
    char payload[256];
    uint32_t cnt = 0;
    uint32_t pub_id = 1;
    uint32_t last_pub, last_ping, last_ota;

    printf("\r\n\r\n========== OneNET MQTT CLIENT ==========\r\n");
    printf("pid=%s  dev=%s\r\n", ONENET_PID, ONENET_DEV);

    mqtt_active = 1;
    if (!mqtt_connect()) {
        mqtt_active = 0;                /* 失败返回，外层过 MQTT_RETRY_MS 再试 */
        mqtt_online = 0;
        return;
    }

    printf("\r\n>>> publishing every %d ms ... (watch OneNET console)\r\n", PUB_PERIOD_MS);
#if OTA_AUTO_CHECK
    printf(">>> auto cloud-OTA check every %lu ms ...\r\n", (unsigned long)OTA_AUTO_CHECK_MS);
#endif

    last_pub  = HAL_GetTick();
    last_ping = last_pub;
    last_ota  = last_pub;

    while (1)
    {
        /* 4) 处理云端下行数据（经重组缓冲，抗 TCP 分片）
         *    先消化两处"保全"下来的数据：
         *    a) stash   —— AT 发送前被 StashRx 搬走的下行命令
         *    b) mqtt pend —— OTA 下载期间链路0 的 +IPD 被 OTA 解析器分流暂存的数据
         *    顺序必须在前：这些都是更早收到的数据
         *    注意：缓冲用 static，mainTask 栈只有 4KB，不能再吃 512 字节 */
        {
            static char pend[512];
            uint16_t pn;
            while ((pn = ESP8266_TakeStash(pend, sizeof(pend))) > 0)
                dl_process(pend, pn);
            while ((pn = app_ota_take_mqtt_pend(pend, sizeof(pend))) > 0)
                dl_process(pend, pn);
        }

        ESP8266_PollRx();           /* v3: DMA 环 -> esp_rx_buf（MQTT 主循环排水点） */
        if (esp_rx_len > 0)
        {
            uint16_t n;
            __disable_irq();
            n = esp_rx_len;
            if (n > ESP_RX_BUF_SIZE - 1) n = ESP_RX_BUF_SIZE - 1;
            memcpy(in, esp_rx_buf, n);
            in[n] = '\0';
            esp_rx_len = 0;
            esp_rx_buf[0] = '\0';
            __enable_irq();

            dl_process(in, n);
        }
        else
        {
            dl_process("", 0);      /* 空转也要检查残包超时 */
        }

        app_ota_poll();     /* MQTT 循环里 OTA（GETFW/自动复位）仍然可用 */

#if OTA_AUTO_CHECK
        /* 4.5) 周期自动查云端升级任务 —— 全自动 OTA 核心（双链路版）
         * MQTT 链路 0 全程在线不再断开：OTA 查任务/下载走链路 1，
         * MQTT 循环只是暂停使用模块（事件组握手保证同一时刻只有一个发送者），
         * 检查窗口内的 LED 下发不再超时 */
        if (ota_manual_req) {
            ota_manual_req = 0;
            last_ota = 0;               /* 强制下面条件成立 */
        }
        if (HAL_GetTick() - last_ota >= OTA_AUTO_CHECK_MS)
        {
            last_ota = HAL_GetTick();
            printf("\r\n[auto] periodic cloud OTA check (MQTT stays online, OTA on link %d) ...\r\n", ESP_LINK_OTA);
            /* 事件组握手：我停发 -> OTA 独立任务在链路 1 干活 -> 等完成 */
            app_ota_request_slot();             /* BIT0：通道让给你了 */
            app_ota_wait_done(90000);           /* 等 BIT1：OTA 干完（90s 兜底） */
            if (app_ota_reboot_pending())
                continue;           /* 固件已入库，下一圈 poll 里 2 秒后复位 */
            printf("[auto] OTA check finished, MQTT link untouched.\r\n");
        }
#endif

        /* 4.6) GUI"上报数据"按钮：立即发布一次（顺带清周期计时） */
        if (mqtt_pub_now) {
            mqtt_pub_now = 0;
            last_pub = HAL_GetTick() - PUB_PERIOD_MS;   /* 让下面 5) 立刻触发 */
        }

        /* 5) 周期上报属性（cnt/led + 温湿度，温湿度来自消息队列的消费缓存） */
        if (HAL_GetTick() - last_pub >= PUB_PERIOD_MS)
        {
            last_pub = HAL_GetTick();
            cnt++;
            s_pub_cnt = cnt;    /* 给 GUI 显示上报次数 */

            sensor_msg_t env;
            char temp_str[12], hum_str[12];
            int  have_env = app_sensor_get_latest(&env);
            if (have_env)
            {
                fmt_x10(temp_str, sizeof(temp_str), env.temp_x10);
                fmt_x10(hum_str,  sizeof(hum_str),  env.hum_x10);
            }

            snprintf(topic, sizeof(topic), "$sys/%s/%s/thing/property/post", ONENET_PID, ONENET_DEV);
            if (have_env)
            {
                snprintf(payload, sizeof(payload),
                         "{\"id\":\"%lu\",\"version\":\"1.0\",\"params\":{"
                         "\"cnt\":{\"value\":%lu},"
                         "\"led\":{\"value\":%s},"
                         "\"temp\":{\"value\":%s},"
                         "\"hum\":{\"value\":%s}}}",
                         (unsigned long)pub_id++, (unsigned long)cnt,
                         app_led_get() ? "true" : "false",
                         temp_str, hum_str);
                {
                    uint16_t len = mqtt_build_publish(topic, payload);
                    printf("\r\n[publish] cnt=%lu led=%d temp=%s hum=%s\r\n",
                           (unsigned long)cnt, app_led_get(), temp_str, hum_str);
                    mqtt_send_pkt(len, "publish");
                }
            }
            else    /* 还没有传感器数据（开机头 5 秒），只报 cnt/led */
            {
                snprintf(payload, sizeof(payload),
                         "{\"id\":\"%lu\",\"version\":\"1.0\",\"params\":{"
                         "\"cnt\":{\"value\":%lu},"
                         "\"led\":{\"value\":%s}}}",
                         (unsigned long)pub_id++, (unsigned long)cnt,
                         app_led_get() ? "true" : "false");
                {
                    uint16_t len = mqtt_build_publish(topic, payload);
                    printf("\r\n[publish] cnt=%lu led=%d (no sensor data yet)\r\n",
                           (unsigned long)cnt, app_led_get());
                    mqtt_send_pkt(len, "publish");
                }
            }
        }

        /* 6) MQTT 心跳 */
        if (HAL_GetTick() - last_ping >= PING_PERIOD_MS)
        {
            last_ping = HAL_GetTick();
            pkt[0] = 0xC0; pkt[1] = 0x00;
            if (mqtt_send_pkt(2, "pingreq")) {
                /* 注意：不要在这里 ClearRx！PINGRESP 在 SEND OK 前后就到了，
                   先清缓冲会把应答擦掉，导致永远超时。直接在残留数据里找模式。
                   残留的下行 set 也不用清——重组缓冲会把 JSON 挑出来，二进制头被丢弃。 */
                if (mqtt_wait_reply(PINGRESP, 2, 3000, "PINGRESP")) {
                    /* 空：主循环下一圈 dl_process 会消化残留数据 */
                } else {
                    printf(">>> keepalive lost, connection may be down\r\n");
                }
            }
        }

        osDelay(5);   /* RTOS: 让出 CPU */
    }
}
