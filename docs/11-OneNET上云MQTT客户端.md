# 11 · app_mqtt.c：OneNET 上云客户端

> 649 行，全工程"业务最重"的文件之一。
> 一句话：**手写了一个 MQTT 最小客户端**——连 OneNET、每 5s 上报温湿度/灯状态、收云端命令控灯、周期查 OTA，全程只靠 AT 指令的 TCP 透传。

---

## 【总】这个文件干了什么

把模块变成 OneNET 平台上的一个"在线设备"：

| 能力 | 怎么实现 |
|---|---|
| 每 5s 上报 cnt/led/temp/hum | 拼 JSON → PUBLISH QoS0 |
| 云端控灯 | 订阅 set 主题 → 解析 `{"led":true}` → 点灯 → 回 set_reply |
| 保活 | 每 30s 发 PINGREQ（协议要求 60s 心跳周期的一半内） |
| 自动 OTA 检查 | 每 OTA_AUTO_CHECK_MS 让位给链路 1（事件组握手） |
| 调试命令 | 串口发 "MQTT" 手动上云、发 "SCAN" 扫热点 |

MQTT 报文是**手拼二进制**的（CONNECT/PUBLISH/SUBSCRIBE/PINGREQ），没引库——QoS0 下协议足够简单，几百字节就能凑合用。

---

## 【分】逐函数速查表

### 命令入口组（4 个）

| 函数 | 大白话 |
|---|---|
| `app_mqtt_on_rx(b)` | **在字节流里认领 "MQTT"/"SCAN" 两个口令**。被中断广播调用，逐字节滑动匹配，匹配上只置标志 |
| `app_mqtt_poll()` | **主循环每 5ms 来问一次**：有口令就干活（起 MQTT 循环 / 扫热点） |
| `app_mqtt_autostart()` | 网页服务器侧"自动上云"的开关，本质就是 `mqtt_req=1` |
| `app_mqtt_is_active()/online()/pub_count()` | 给 GUI 看的小只读变量 |

### 报文构造组（4 个）

| 函数 | 大白话 |
|---|---|
| `mqtt_remlen(p,len)` | **把长度写成 MQTT 的"变长编码"**。规范：每字节低 7 位是数据、最高位是"后面还有"，128 一节 |
| `mqtt_put_str(body,bl,s)` | **写一个 UTF-8 字符串** = 2 字节长度 + 内容（MQTT 里字符串都这么装） |
| `mqtt_build_connect()` | **自我介绍报文**：协议名 MQTT、等级 4(3.1.1)、flags=0xC2（clean session+用户名+密码，少了会被 OneNET 拒）、三元组=设备名/产品ID/Token |
| `mqtt_build_publish(topic,payload)` / `mqtt_build_subscribe(topic)` | **发数据 / 订阅**报文，格式都是"头 + 变长长度 + 主题 + 内容" |

### 收发组（2 个）

| 函数 | 大白话 |
|---|---|
| `mqtt_send_pkt(len,title)` | **发报文三步走**：StashRx 保全下行数据 → AT+CIPSEND → 等 `>` → SendRaw → 等 SEND OK |
| `mqtt_wait_reply(pat,plen,tmo,name)` | **在字节流里等二进制应答**。CONNACK=20 02 00 00、SUBACK=0x90、PINGRESP=D0 00；顺带盯 "CLOSED"（Token 错了服务器会踢人） |

### 下行重组组（3 个，本文件最精彩的部分）

| 函数 | 大白话 |
|---|---|
| `json_complete_len(s,max)` | **量出一个完整 JSON 对象多长**。数花括号配平，字符串里的 `{}` 和转义要跳过；**必须二进制安全**（用 memchr 不用 strchr，见下） |
| `dl_process(chunk,n)` | **攒包裹**：残片追加进 512B 缓冲 → 逐个提取配平的 JSON 执行 → 尾巴留下等下一段；超 4s 没配齐就丢弃防污染 |
| `mqtt_handle_downlink(s)` | **执行云端命令**：记下命令 id → 解析 "led" 置灯 → **回 set_reply**（不回平台就显示"设备响应超时"=10411） |

### 连接与主流程组（3 个）

| 函数 | 大白话 |
|---|---|
| `wifi_is_joined()` | **问模块"你已经连上路由器了吗"**：AT+CIFSR 报 STAIP 且不是 0.0.0.0 = 已入网，免重新 CWJAP（省 3-6s，OTA 检查掉线窗口的大头） |
| `mqtt_connect()` | **上云五连**：关 AP 服务器 → CIPMUX=1 → SpeedUp → STA 模式/入网 → TCP 连 OneNET → MQTT CONNECT → SUBSCRIBE |
| `app_mqtt_run()` | **在线主循环**：消化 stash/pend 残留 → 排水+重组下行 → OTA 轮询 → 周期自动查 OTA（事件组让位）→ 每 5s 上报 → 每 30s 心跳 → osDelay(5) |

---

## 【分】三个值得记住的设计

### ① 下行重组——为什么不能收到就执行

实测踩过的坑：TCP 是流，一条命令可能劈成两片到达：

```
先到: {"id":"103","ver...          ← 当半截命令回执并丢值
后到: ...ion","params":{"led":false}} ← 又被当新命令执行
→ 一条命令执行两次 / 错位
```

解法就是"攒齐再拆"：括号配平才算一条完整命令。附带两个细节：

- **二进制安全**：MQTT 报文头里有 0x00 字节，旧版用 strchr/NUL 判断，一条完整的 set 会在 0x00 处被截断当垃圾丢掉 → 10411。改成 memchr/带长度搜索后修复；
- **残包超时**：后半截真丢了的话，残片永远留在缓冲里污染下一条命令，所以 4s 配不齐就扔。

### ② 发送前的 StashRx 与残留消化顺序

`mqtt_send_pkt` 发送前调 `ESP8266_StashRx()`——把"刚到还没处理"的下行数据搬进保险柜而不是扔掉。主循环**第一件事**就是消化两处暂存（stash + OTA 期间链路0 的 pend），顺序在前因为它们是更早收到的数据。

心跳那段注释也点了一个原则：**PINGRESP 到达时机不定，先清缓冲会把应答擦掉**——正确做法是"不清，在残留里找模式，剩下的交给重组缓冲消化"。这是 v3 缓冲管理的统一哲学：数据是别人的劳动成果，清理≠销毁。

### ③ 双链路让位的握手

周期 OTA 检查时 MQTT **不再断开重连**（老版断链导致 10411 + 检查窗口 LED 下发超时）：

```
MQTT 循环: app_ota_request_slot()   → BIT0 "通道让给你了"
OTA 任务:  在链路 1 干活（查任务/下载）
MQTT 循环: app_ota_wait_done(90000) → 等 BIT1 "干完了"
```

链路 0 全程在线，OTA 走链路 1，两个发送者用事件组保证**同一时刻只有一个在用模块**。

---

## 【总】收口

对照前面读过的文件，这个文件把所有地基都用上了：

| 地基（来自） | 在这里的用法 |
|---|---|
| DMA 环 + PollRx（09） | 每圈排水，等应答靠轮询不是中断 |
| StashRx/TakeStash（09） | 发送前保全下行命令，主循环开头消化 |
| +IPD 剥包裹（10） | 重组缓冲解析云端 JSON |
| CIPSEND 等 `>` + SendRaw（10） | mqtt_send_pkt 同款三步走 |
| 事件组（08） | MQTT 与 OTA 跨任务握手 |
| 二进制报文手拼 | 不引库，QoS0 够用——和 Bootloader 手写 CRC 是同一种"最小实现"哲学 |

**一句话**：MQTT 协议没什么神秘的——就是"头 1 字节 + 变长长度 + 内容"的几种固定格式；真正费心思的是**不完整的字节流**（TCP 分片、0x00 截断、残包、应答时机不定），这个文件 2/3 的代码都在处理这些"不是理想情况"的情况。

---

## 自测

1. `mqtt_remlen(300)` 会写出哪几个字节？（提示：300 = 128×2+44）
2. 为什么 `mqtt_connect()` 里 CWJAP 之前要先查 `wifi_is_joined()`？不查会怎样？
3. 云端下发 `{"id":"7","params":{"led":true}}`，设备一共要回什么？不回的后果是什么？
4. `json_complete_len` 里 `in_str` 状态是防什么的？如果 JSON 字符串值里含 `}` 会怎样？
5. 心跳失败后为什么不清缓冲重试，而是"在残留数据里找 PINGRESP"？
