# 14 · app_ota.c（1203 行）—— 三路 OTA（总览篇）

> 最难也最大的文件。讲法：先整体地图，再分三次细读（流式引擎 / 串口+局域网路 / 云端路）。

## 【总】一句话

**三条通道把新固件字节流喂进同一个"流式引擎"，引擎边收边写 W25Q128 并算 CRC，收齐写 12 字节 flag，复位交给 Bootloader。**

## 三条通道

| 通道 | 触发方式 | 数据来源 |
|---|---|---|
| 串口（阶段3） | USART1 敲 `OTA` → 回 READY → 发 `SIZE:<n>` → 发 .bin | 电脑串口助手 |
| 局域网（阶段4） | 敲 `GETFW` → 局域网 HTTP 下载 | 局域网电脑上的 HTTP 服务器 |
| 云端（阶段5） | 敲 `CLOUD` / GUI 按钮 / MQTT 每 60s 自动检查 | OneNET 云端任务 |

三路最后都汇入 `ota_stream_feed()`——**入口不同，出口唯一**。

## 升级包格式（PC 端 make_ota_pkg.py 生成）

```
[0..3]  固件大小 uint32 小端
[4..7]  CRC32（zip 算法，与 Bootloader 一致）
[8..]   app.bin 原始数据
```

前 8 字节是"快递单"，由流式引擎自己识别；调用者只管喂原始字节。

## 核心思想：流式（为什么不再要 32KB RAM）

- 旧方案"先收进 RAM 再写 Flash"，LVGL 固件 280KB 直接装不下；
- 新方案：**下载开始前**先用 64KB 块擦清空 W25Q 前 1MB（2~3s，此时链路上还没有数据流，不怕丢包），然后 +IPD 数据一到就**边解析边按页写 W25Q，同时增量算 CRC**；
- 速度账：写 W25Q ≈ 85KB/s，ESP8266 串口转发上限 11.5KB/s，富余 7 倍，永不积压；
- 收齐 → CRC 比对 → 写 flag → 自动复位。最终裁决权在 Bootloader 搬运前那次校验（不过就保留旧 App，不变砖）。

## 串口通道为什么必须先发 SIZE 行

擦除要 2~3 秒，115200 波特率下会涌进 30KB+ 数据，没有握手必丢字节。
先声明大小 → 擦完再放数据流，顺序就安全了。
HTTP 通道没这个问题：GET 请求是我们自己发的，**擦完才开始请求**。

## W25Q128 布局（与 Bootloader 一致）

```
扇区 0  0x000000  flag: "OTA1" + size + crc32（12 字节）
扇区 1~ 0x001000  固件数据
```

## 函数地图（按职责分组，细读时逐个过）

**① 流式引擎（收字节→写 Flash→算 CRC 的心脏）**
`ota_stream_reset` / `ota_crc_step`（逐位 CRC，和 Bootloader 同算法）/
`ota_stream_flush`（4KB 缓冲落盘）/ `ota_stream_body`（固件体入库）/ `ota_stream_feed`（喂字节入口，先剥 8 字节包头）/ `ota_stream_finish`（收齐判定）

**② W25Q 操作**
`ota_erase_fw_area`（64KB 块擦清 1MB）

**③ 串口通道**
`ota_ring_push/pop`（128B 手工环形队列，收 SIZE 行用）/
`app_ota_on_rx`（中断里逐字节进来，认 "OTA"/"GETFW"/"CLOUD" 命令字）/ `app_ota_poll`（主循环周期调：串口 OTA 状态机在这里跑）

**④ +IPD 分流（HTTP 数据从 MQTT 数据里摘出来）**
`ipd_reset` / `ipd_feed`（+IPD 包裹头解析状态机）/
`mqtt_pend_push` / `app_ota_take_mqtt_pend`（OTA 下载期间链路 0 收到的 MQTT 数据暂存，下载完还给 MQTT 主循环）

**⑤ 局域网 HTTP 通道**
`ota_find_client_ip`（从 +IPD 里找电脑 IP）/ `app_ota_wifi_run`（GETFW 全流程）

**⑥ 云端通道**
`cloud_http_json`（链路 1 发请求收 JSON）/ `ota_tcp_connect` / `app_ota_cloud_run`（上报版本→查任务→下载→关单，阻塞式全流程）/
`ota_http_send_and_collect`（HTTP 请求+收集响应）/ `ota_link_cleanup`（收尾：排干+关链路+探活）

**⑦ 任务与握手**
`ota_task`（睡在事件组上，被 request_slot 唤醒）/ `app_ota_task_create` / `app_ota_request_slot`（MQTT 让位）/ `app_ota_wait_done`（MQTT 等 OTA 干完）

**⑧ 对外小接口**
`app_ota_reboot_pending` / `app_ota_gui_status`（给 GUI 进度）/ `app_ota_manual_check`（GUI 按钮置标志）

## 【总】读这份文件的路线

1. 先读流式引擎 6 个函数（约 220 行）——全文件的"心脏"，其余都是给它喂数据的；
2. 再读串口通道（on_rx + poll 状态机）——理解"握手"为什么存在；
3. 最后读云端通道（cloud_run + http_send_and_collect）——最长但套路熟悉（CIPSEND 三步走）。

事件组让位、mqtt_pend 暂存、+IPD 分流在 11 笔记已有地基，对照着看。

## 补1：云端 OTA 不是"云端推送"，是设备主动"打电话问"

### 常被误解的一点

固件**不是**设备上传的，也**不是**云端主动"通知"单片机下载：

```
人（你）用电脑在 OneNET 控制台上传 ota_package.bin → 建成一个"升级任务"
                                                          ↓
设备每 60 秒自己发一次 HTTP 请求问："有我的任务吗？"（check 接口）
                                                          ↓
有任务 → 拿 tid + size → GET .../{tid}/download 整包下载 → 写 W25Q → 关单
```

**MQTT 通道全程没有参与"通知"**。设备即使没收到任何消息，只要在轮询，就能发现新任务。原因：ESP8266 是客户端，不可能被云端主动"叫醒"（没有长连接推送机制，只能靠轮询）。

### 60 秒检查在哪一行

在 `app_mqtt.c` 主循环的 4.5 节（不是 app_ota.c）：

```c
#if OTA_AUTO_CHECK                       // app_config.h 里 =1
if (ota_manual_req) { ota_manual_req = 0; last_ota = 0; }   // GUI 按钮：强制立刻查
if (HAL_GetTick() - last_ota >= OTA_AUTO_CHECK_MS) {        // 60000ms = 1 分钟
    last_ota = HAL_GetTick();
    app_ota_request_slot();        // BIT0：告诉 OTA 任务"链路让给你了"
    app_ota_wait_done(90000);      // 等 BIT1：最多等 90 秒
}
#endif
```

所以"1 分钟"这个数字两处相关：`OTA_AUTO_CHECK_MS 60000UL`（检查周期）和 `wait_done(90000)`（单次检查的兜底超时，90s > 下载耗时）。

### 三个触发源，同一个出口

| 触发 | 入口 | 走向 |
|---|---|---|
| 每 60s 自动 | `app_mqtt.c` 4.5 节 | request_slot → ota_task → cloud_run |
| GUI "检查更新" | `app_ota_manual_check()` 置 `ota_manual_req` | 下一圈主循环把 last_ota 清零 → 立刻触发同上 |
| 串口敲 `CLOUD` | `app_ota_on_rx` 置标志 → `app_ota_poll()` | 直接调 cloud_run（同步阻塞） |

### cloud_run 的五步（HTTP 动作序列）

1. 关 AP 服务器 → `AT+CWMODE=1` 切 STA → 未入网则 `CWJAP` 连路由器；
2. `AT+CIPSTART=1,"TCP",OTA_CLOUD_HOST,port` 连 OneNET（**走链路 1**）；
3. `POST /fuse-ota/{pid}/{dev}/version` 上报当前版本（s_version/f_version）；
4. 重连后 `GET /fuse-ota/{pid}/{dev}/check?type=1&version=xxx` → 拿 tid / size；
5. `GET /fuse-ota/{pid}/{dev}/{tid}/download` 整包下载 → 流进流式引擎 → 收齐写 flag → 关单上报 → 复位。

注意第 3、4 步之间要**重连**：请求头写了 `Connection: close`，服务器答完就断。

---

## 零基础补充：三个词的大白话

### 1. "这一阶段"在干嘛

固件从网络/串口来到设备，必须先**存进 W25Q128**（仓库），等重启后由 Bootloader 搬进片内 Flash。
"流式引擎"就是**负责"把字节存进仓库"的那段代码**——它是所有下载通道的共同终点：

```
串口发 / HTTP 下载 / 云端下载  ──字节──> 【流式引擎】──> W25Q128
```

换通道，只需换"谁往这里喂字节"，引擎一行不用改。

### 2. "流式"是什么意思

| | 整包接收（旧方案） | 流式（现在） |
|---|---|---|
| 做法 | 先把 280KB 全收进 RAM，收完再写 Flash | 来一块写一块，RAM 只占 4KB |
| 需要 RAM | 280KB（STM32F407 总共才 128KB，根本不够） | 4KB |
| 断网/断电 | 全白收，从零开始 | 已写入的还在，可重试 |
| CRC | 收完再从头算一遍 | 边收边算，不额外遍历 |

**"流"= 水管里的水**：不从"整桶水"角度处理，而是"来一滴处理一滴"。CPU 看到的是"又来了 1460 字节"，而不是"来了一个 280KB 的文件"。

### 3. "漏斗"比喻的三层含义

```
        上口很宽：谁来都行、一次来多少都行（1 字节 / 1460 字节 / 8KB）
              ↓
        中间有个 4KB 量杯：攒够 4KB 才往下倒（wbuf）
              ↓
        下口固定节奏：每次都是 4KB 落盘、256B 一页写（flush）
```

- **上宽**：`ota_stream_feed()` 对输入毫无要求——TCP 分片可能 1460B，串口环可能一次只给 6B，都能吃；
- **中间攒**：W25Q 写一次要发命令+地址+数据+等 BUSY，很贵。攒 4KB 一次写，摊薄开销；
- **下窄**：`flush()` 恒定动作，不关心上游怎么喂。

漏斗的另一个含义是**只进不出**：数据进去就变成 Flash 里的 0/1，没有"读回来"这回事（读回来是 Bootloader 的事）。

### 4. "JEDEC 自检"是什么

`W25Q128_ReadJedecID()` 发命令 `0x9F`，芯片回 3 个字节：**厂商 + 容量 + 型号**。

```
正常值 0xEF4018
   EF       = Winbond（华邦）
   40       = SPI Flash 系列
   18       = 容量 2^0x18 = 16MB（128Mbit）
```

读回 `0x000000` 或 `0xFFFFFF` → 说明 SPI 总线不通（没接/供电/引脚错/CS 不对），此时**立刻放弃**，不要白擦 2~3 秒再失败。

一句话：**开工前先敲敲门，问一句"你是 W25Q128 吗？"** 答不上来就别动工。这就是"自检"。

---

## 补2：两个高频疑问

### Q1：wbuf 只剩一点点空间，这时来一大串数据会溢出吗？

**不会。** `ota_stream_body()` 是个 `while` 循环，一次 feed 会被切成好几笔：

```c
while (left > 0) {
    room = 4096 - wbuf_cnt;          // 还能装多少
    take = (left < room) ? left : room;   // 只取"装得下"的那部分
    memcpy(wbuf + wbuf_cnt, d, take);
    wbuf_cnt += take;  d += take;  left -= take;
    if (wbuf_cnt >= 4096 || ...) flush(); // 满了就倒，倒完 wbuf_cnt=0
}
```

举例：wbuf 已装 4090，一次来了 8000 字节：

| 轮次 | room | take | 装完 wbuf_cnt | 动作 |
|---|---|---|---|---|
| 1 | 6 | 6 | 4096 | flush → 落盘 4KB，wbuf_cnt=0 |
| 2 | 4096 | 4096 | 4096 | flush → 再落盘 4KB |
| 3 | 4096 | 3898（剩的） | 3898 | 不满也不到末尾，留着等下次 |

**核心**：`take = min(left, room)` 保证每次只搬"杯子装得下"的量，永不越界。一次 feed 触发 0~n 次 flush，调用者完全无感。

顺带一个边界：最后一块常常不足 4KB（比如最后只剩 1000 字节），此时靠 `got + wbuf_cnt >= size` 这个条件强制 flush——**收尾那一笔永远不会卡在杯子里**。

### Q2：Bootloader 已经在搬了，App 这里为什么也在搬？

因为这是**两段不同的搬运**，中间隔着一个仓库：

| 段 | 搬运方向 | 谁干 | 什么时候 | 用什么接口 |
|---|---|---|---|---|
| ① DMA 搬 | 串口 DR → 16KB 环 | DMA 硬件 | 收数据的那一刻 | 硬件自动 |
| ② **入库** | 网络字节（RAM）→ W25Q128 | **App**（本文件） | 下载过程中 | SPI（`W25Q128_BufferWrite`） |
| ③ **上架** | W25Q128 → 片内 Flash 0x08008000 | **Bootloader** | 复位之后 | SPI 读 + 内部 Flash 编程 |

比喻：**② 是把快递从门口搬进仓库；③ 是把仓库里的货摆上货架。**

为什么非要分两段？**因为 App 搬不了自己**：程序正在片内 Flash 上执行（XIP），擦写同一块 Flash 时 CPU 取指会停摆/出错；而且万一新固件是坏的，旧 App 已经被擦掉就彻底变砖。

所以设计成：
- **App 只敢动外面的仓库**（W25Q128，16MB，坏了也只坏仓库）；
- **片内 Flash 只交给 Bootloader 动**（它不在被擦的区域内，安全）；
- 中间用 12 字节 flag 传递"货已备好"的信号（见 02/15 笔记）。

---

## 补3：各级缓冲里到底装的是什么？有没有"不能切断"的数据？

### 先分清 5 个缓冲，内容完全不同

| 缓冲 | 大小 | 装的内容 | 有结构吗 |
|---|---|---|---|
| `s_dma_ring` | 16KB | **原始串口字节**：`+IPD,1,1460:` 头、HTTP 头、固件、`OK`、`SEND OK`……全都在 | 有（混在一起） |
| `esp_rx_buf` | 8KB | 同上，只是被搬到 CPU 侧 | 有 |
| `tmp` | 8KB | 同上的一份快照（关中断拷贝） | 有 |
| `ipd_feed` 的输出 | — | HTTP 头 + body（8B 包头 + 固件） | 半有 |
| **`wbuf`** | **4KB** | **纯固件字节**——头全被剥掉了，就是 `app.bin` 的原文 | **无，纯二进制** |

所以"积攒的数据"要看在哪一层：**在 wbuf 里攒的，是已经没有任何结构语义的固件字节**。

### 哪些数据"不能切断"

按层看，"必须攒齐才能处理"的东西有 4 种：

| 单元 | 大小 | 谁来攒 | 切断了会怎样 |
|---|---|---|---|
| `+IPD,<id>,<len>:` 包头 | 变长（约 10~15B） | `ipd_feed()` 逐字符状态机 | 认不出包裹，正文字节定位全错 |
| HTTP 响应头 | 到 `\r\n\r\n` 为止 | `http_hdr[]` 攒到空行 | 分不清是头还是 body，把 `Content-Length` 当固件写进去 |
| 8 字节升级包头 | 8B | `hdr[8] + hdr_cnt` | size/crc 读错，整个下载报废 |
| 整份固件 | 280KB | `got` 对比 `size` | CRC 验不过 → 不写 flag（这是"整体不可分"的极致） |

前 3 种都是"**攒够就解析**"：状态机记着"已经攒了几个字节"，下一个数据包接着攒，不要求一次到齐。
第 4 种则根本不需要在内存里完整——CRC 是滚动的，边收边算，**只在最后比一次**。

### 那"切断"到底会不会出问题？

**进入 wbuf 之后的切分是完全安全的**，因为：

1. **CRC 是逐字节滚的**，切在哪都不影响结果（加法/异或类运算天然可分段）；
2. **4KB 是页的整数倍**（4096 = 16×256），所以每次 flush 都正好卡在 256B 页边界上，永远不会出现"一页被切成两半"；
3. 收尾那笔不足 4KB 的 flush 可能跨页——但 `W25Q128_BufferWrite()` 内部会自动拆成 256B 段，**跨页的麻烦被 BSP 层吃掉了**。

### 一句话

> **结构性数据（包头/HTTP头/+IPD头）必须"攒齐再解析"，各有自己的计数器；
> 固件正文是最没结构的东西，切成 4KB 还是 1 字节都无所谓——CRC 和页写都不在乎。**

### 补充：真正会被"切断"伤害的只有一种情况

串口层如果按"半截字节"处理会出错——但物理上不可能：**UART 一次中断/DMA 一次搬运的最小单位就是 1 个完整字节（10 bit：起始+8数据+停止）**，不存在"半个字节"这种状态。所以底层的完整性由硬件保证。

---

## 补4：+IPD 是什么？8 字节包头去哪了？wbuf 在哪？

### Q1：+IPD 是什么

ESP8266 收到网络数据后，**不认识"HTTP"，只认识"字节"**。为了让你知道"这段字节属于哪条连接、有多长"，它给每段数据套一个标签再从串口吐出来：

```
+IPD,<链路号>,<长度>:<正文>
  ↑          ↑       ↑
  │          │       └─ 后面紧跟这么多字节的正文
  │          └─ 0 = MQTT 链路，1 = OTA/HTTP 链路
  └─ "IP Data"：我收到网络数据了
```

实例：

```
+IPD,1,1460:GET / HTTP/1.1\r\nHost: ...
└── 标签 ──┘└────── 正文 1460 字节 ──────┘
```

- **不是 HTTP 的一部分**，是 AT 固件自己的封装。发 `AT+CIPDINFO=0` 可以关掉链路号/长度部分，但本工程保留了。
- 为什么要它：串口是**一条线**，上面同时跑着链路 0 和链路 1 的数据。不标"这是哪条链路的、多长"，MCU 根本分不清哪段是 MQTT、哪段是固件。
- `ipd_feed()` 就是剥这层标签的状态机：`IPD_SEEK`（找 `+IPD,`）→ 解析 id/len → `IPD_DATA`（照长度吞正文）。

### Q1·补：+IPD 只是"标链路"吗？——不止，它有三重作用

链路号只是其中一项，**真正不可省的是"长度"**。

```c
+IPD,1,1460:<1460 字节二进制>
     ↑  ↑
     │  └── 长度：接下来 1460 字节是正文，第 1461 字节起是别的东西
     └───── 链路号：0=MQTT、1=OTA
```

| 作用 | 少了会怎样 |
|---|---|
| **① 边界（长度）** | 根本不知道正文到哪结束 |
| **② 归属（链路号）** | 不知道这段字节该交给 MQTT 还是 OTA |
| **③ 身份（`+IPD` 本身）** | 分不清"网络数据"和"模块自己的应答" |

**为什么"长度"最关键**：串口上同时跑着三类文本——

```
OK                ← 模块应答
SEND OK           ← 模块应答
+IPD,1,1460:...   ← 网络数据
```

后面两类都是"数据"，但固件正文是**任意二进制**，里面完全可能出现 `OK`、`+IPD,` 这样的字节序列。所以：

- 靠"找关键字"判断边界 → 会在固件二进制里误判，把数据当命令；
- 靠"长度计数"判断边界 → `ipd_remain` 从 1460 递减到 0 才收工，**中途看见什么字符都不管**。

这也是 `ipd_feed()` 的两个状态存在的理由：`IPD_SEEK` 阶段才做文本匹配（找 `+IPD,`），一旦进入 `IPD_DATA` 就纯粹数字节，**不再看内容**。所以"数据里恰好有 OK"完全不影响。

**一句话**：`+IPD` 是模块给每段网络数据贴的"快递单"——写着**从哪来（链路号）**、**有多长（长度）**、**这是快递不是通知（+IPD 标记）**。三者缺一不可，其中长度是二进制传输的命根子。

---

### Q2：这里的"包头"是 8 字节吗？——是，但要和另一个"12 字节"分清

全链路有**两套完全不同的元数据**，很容易混：

| | 8 字节升级包头 | 12 字节 flag |
|---|---|---|
| 位置 | 紧跟 HTTP 正文开头（固件数据本身的最前面） | W25Q128 **扇区 0**（0x000000） |
| 内容 | `[固件大小(4B)][CRC32(4B)]` | `["OTA1"(4B)][大小(4B)][CRC(4B)]` |
| 谁生成 | PC 打包脚本 `make_ota_pkg.py` | 设备自己（`ota_stream_finish`） |
| 谁读 | App 的 `ota_stream_feed()` | Bootloader 的 `do_upgrade()` |
| 会不会进 W25Q | **不会**（只在 RAM 的 `hdr[8]` 里过一下） | 会，写在扇区 0 |
| 何时存在 | 下载过程中 | 全部收完 + CRC 通过之后才写 |

**8 字节包头不进 Flash 的原因**：它是"随货同行的装箱单"，`feed()` 读完就扔了——真正的货（固件）从 `OTA_FW_ADDR = 0x001000` 开始原样落盘，**一个多余字节都不带**。所以 W25Q128 里 0x001000 之后的 280KB 和 PC 上的 `app.bin` 逐字节相同。

**12 字节 flag 才是"留在仓库门口的提货单"**：Bootloader 开机只看扇区 0。空扇区（全 0xFF）= 没活干，直接跳 App；有 `OTA1` = 有新货，去搬。

### Q3：W25Q128 的布局（16MB 只用前 1MB）

```
0x000000 ~ 0x000FFF   扇区 0      12 字节 flag（其余空）
0x001000 ~ 0x0FFFFF   扇区 1~255  固件（最多 864KB 有效，实际擦掉整 1MB）
0x100000 ~ 0xFFFFFF   扇区 256~   闲置（曾经放过旧固件备份，已废弃）
```

- 固件从 **0x001000**（= 4KB，扇区 1 开头）开始，不是从 0 开始——因为 0 要留给 flag；
- 下载前 `ota_erase_fw_area()` 会把**整个前 1MB 连 flag 扇区一起擦掉**（16 次 64KB 块擦），所以 flag 必然在 `finish()` 里重写；
- 擦 1MB 是老规矩：固定擦这么多，不管固件实际多大，图省事（Bootloader 那边也是固定擦 9 个扇区）。

### Q4：wbuf 这 4KB 从哪来

```c
typedef struct { ... uint8_t wbuf[OTA_WBUF_SIZE]; ... } ota_stream_t;
static ota_stream_t s_stream;      // 全局静态变量，不在任何函数栈上
```

- `static` 全局变量 → 编译进 **`.bss` 段（ZI，零初始化区）** → 落在**主 SRAM 0x20000000 区**；
- **不在栈上**：4KB 放栈里的话，otaTask 栈得给 8KB+，不值；
- **不在 CCM**：本文件里只有第 989 行的 `tmp[8KB]` 带 `__attribute__((section(".ccmram")))`，`wbuf` 没有这个属性，所以留在主 SRAM。

对照一下本工程的大缓冲都住在哪：

| 缓冲 | 大小 | 位置 | 为什么放这 |
|---|---|---|---|
| `s_dma_ring` | 16KB | 主 SRAM | DMA 够不到 CCM |
| `esp_rx_buf` | 8KB | CCM | 纯 CPU 读写，腾主 SRAM |
| `tmp`（OTA 快照） | 8KB | CCM | 同上 |
| **`wbuf`** | **4KB** | **主 SRAM** | 没加 section 属性，默认归 .bss |

### Q5：这一部分就是"App 通过 WiFi 模块从云端下载到外设 Flash"吗

**是，但只描述了三段搬运中的第 ② 段。** 精确说法：

```
① 云端 → 模块串口 → DR → DMA → 16KB 环 → 8KB 缓冲 → 剥 +IPD/HTTP 头
                                                        ↓
② 【流式引擎】把纯固件字节 → 4KB wbuf → W25Q128（0x001000 起）  ← wbuf 在这里
                                                        ↓
③ 复位后 Bootloader 把 W25Q128 → 片内 Flash 0x08008000
```

- 本文件（`app_ota.c`）负责的是 **① 的解析 + ② 的入库**；
- **③ 不是它干的**，那是 Bootloader 的 `do_upgrade()`；
- **App 从头到尾没有碰过片内 Flash 的 App 区**——它只写外部的 W25Q128。这是铁律（App 擦不了自己）。

所以"下载到外设 Flash"这句话要改成：**"App 把固件下载到外部 SPI Flash（W25Q128）；片内 Flash 由 Bootloader 在下次开机时写"**。

---

## 细读 1：流式引擎 6 函数 + 擦除（约 250 行）

### 【总】

一句话：**一个只进不出的"漏斗"——上头任何人随便倒字节，下头永远按 4KB 整齐地写进 W25Q，顺手把 CRC 算了。** 上游（串口/HTTP/MQTT）完全不用管协议，只管喂。

### 数据结构先认人（ota_stream_t 的 11 个字段）

```c
typedef struct {
    uint8_t  active;      // 0=没开工 1=已武装(等包头) 2=包头已过(收正文)
    uint8_t  bad;         // 1=包头非法 → 后面来什么都扔（一键停机）
    uint8_t  done;        // 1=收齐了
    uint32_t size;        // 包头解析出的固件大小
    uint32_t crc_want;    // 包头里的期望 CRC（PC 算的）
    uint32_t crc_calc;    // 增量 CRC 内部态（边收边滚）
    uint32_t got;         // 已落盘字节数（wbuf 里的不算）
    uint8_t  hdr[8];      // 包头暂存（可能分几次才凑齐 8 字节！）
    uint32_t hdr_cnt;     // 包头已凑了几个
    uint8_t  wbuf[4096];  // 落盘攒批缓冲
    uint32_t wbuf_cnt;    // wbuf 里现有几个
} ota_stream_t;
```

### 逐函数

**① `ota_crc_step(crc, d)` —— 逐位 CRC（03 笔记的算法本尊）**

```c
crc ^= d;
for (b = 0; b < 8; b++)
    crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
```

- 多项式 0xEDB88320 = 反射版 0x04C11DB7，右移 = 低方向，和 PC 端 zlib 完全同参；
- **为什么叫"增量"**：普通 CRC 要"整段数据一起算"，这里每次只进 1 个字节、内部态 `crc_calc` 滚着走——**这正是流式的灵魂**：数据来一个算一个，不需要攒全 280KB；
- 初值 0xFFFFFFFF 在 `ota_stream_reset` 里给，**末态取反留给 finish**（标准 CRC-32/ISO-HDLC 的 in/out 都取反，中途不能取）。

**② `ota_stream_reset()` —— 每次下载前的"清台"**

`memset(&s_stream,0,...)` + `crc_calc=0xFFFFFFFF`。**忘调它** = 上一轮的 got/size 残留，新下载直接从一半开始，CRC 必错。所以 `ota_http_send_and_collect` 每次重试都会重新 reset。

**③ `ota_stream_flush()` —— 4KB 落盘**

```c
W25Q128_BufferWrite(OTA_FW_ADDR + s_stream.got, wbuf, wbuf_cnt);
s_stream.got += s_stream.wbuf_cnt;  s_stream.wbuf_cnt = 0;
```

`got` 的定义在此刻确立：**只统计已落盘的**。写地址 = 固件区起点 + 已落盘量，所以无需额外变量。

**④ `ota_stream_body(d, n)` —— 正文入库（漏斗的下半截）**

```c
while (left > 0) {
    take = min(left, 4096 - wbuf_cnt);      // wbuf 还能装多少
    memcpy(wbuf + wbuf_cnt, d, take);       // ① 装进去
    for (i...) crc_calc = ota_crc_step(crc_calc, d[i]);   // ② 每字节滚 CRC
    wbuf_cnt += take; d += take; left -= take;
    if (wbuf_cnt >= 4096 || got + wbuf_cnt >= size)   // ③ 满批 或 已收齐
        flush();                             //    → 落盘 + 更新进度
    if (got >= size) { done = 1; return; }
}
```

两个细节：
- **flush 的第二个条件 `got + wbuf_cnt >= size`**：最后一块不足 4KB 也要立即落盘——收齐的判定以"落盘量"为准，卡在 wbuf 里的字节不算数；
- **进度 = got（落盘量）不是收货量**：GUI 看到的百分比是"已安全入库"的比例，不是"已收到"——更诚实。

**⑤ `ota_stream_feed(d, n)` —— 唯一入口（漏斗的上半截）**

```c
while (n > 0) {
    if (hdr_cnt < 8) {                       // 阶段A：凑包头
        take = min(8 - hdr_cnt, n);
        memcpy(hdr + hdr_cnt, d, take); hdr_cnt += take; ...
        if (hdr_cnt >= 8) {
            size / crc_want = hdr[0..3] / hdr[4..7]
            if (size==0 || size&3 || size>864KB) { bad=1; return; }  // 三道检查
            active = 2;                       // 转入正文阶段
        }
    } else {                                  // 阶段B：喂正文
        remain = size - got - wbuf_cnt;       // 还差多少才收齐
        take = min(n, remain);
        ota_stream_body(d, take);
        d += take; n -= take;
        if (done) return;                     // 尾随字节（\r\n 等）直接丢
    }
}
```

为什么包头要"凑"：**包头可能被 TCP 分片劈成 2+4+2 三段到达**——不能假设第一次 feed 就有完整 8 字节。`hdr[8]+hdr_cnt` 就是为此存在的。
为什么收齐后不 return 而是继续吞：HTTP body 后面服务器可能还带尾巴字节，多余部分**丢弃不报错**（`done` 一置，后面喂什么都是空操作）。
为什么 size 要 4 字节对齐：片内 Flash 按 32 位字编程，不对齐最后一笔写不进去（Bootloader 的 do_upgrade 同款检查）。

**⑥ `ota_stream_finish()` —— 验收 + 写单**

```c
if (bad)  → reset, return 0
if (!done) → "incomplete (x/y)" → reset, return 0        // 30s 静默超时会走到这
crc = crc_calc ^ 0xFFFFFFFF;                              // 末态取反
if (crc != crc_want) → "CRC FAIL" → reset, return 0       // 货不对 → 不写单！
EraseSector(0x000000);                                     // 擦旧单
flag = ["OTA1"][size][crc_want] → BufferWrite(0x000000, 12) // 写新单
```

**失败路径全部不写 flag**——这就是 15 笔记"先货后单"的落地：无论怎么失败，Bootloader 下次开机看到的都是空扇区，旧 App 照跑，设备永不变砖。

**⑦ `ota_erase_fw_area()` —— 开工前清仓**

JEDEC 自检（0xEF4018 才算总线通）→ 16 次 `EraseBlock64K` 清 0x000000~0x0FFFFF（**连 flag 扇区一起清**，所以 flag 要在 finish 时重写）→ 打印耗时。放在**发 GET 之前**（模块 2KB 接收缓冲，擦除期间不能有数据流）。

### 【总】一图收口

```
串口环/HTTP body/MQTT ──任意大小随便喂──> feed()（剥8B包头，可能分几次凑齐）
                                            │ 正文
                                            ↓
                                        body()（塞wbuf+滚CRC）
                                            │ 满4KB 或 收齐
                                            ↓
                                        flush()（256B页写W25Q，got+=n）
                                            │ 收齐后
                                            ↓
                                        finish()（CRC对 → 擦flag扇区 → 写12B）
```

三个"防御性设计"值得抄走：**bad 一键停机**（错的数据后续全扔）、**收齐判定以落盘为准**、**失败一律不写 flag**。

---

## 细读 2：串口通道（on_rx + poll + SIZE 握手，约 170 行）

### 【总】

**电脑用串口助手把 .bin 发给板子**——这条通道最原始、也最可靠（不依赖 WiFi、不依赖云）。它分三步走：

```
① 敲 "OTA"        → 板子回"准备好了，先告诉我多大"
② 敲 "SIZE:280908" → 板子校验 → 擦 1MB（2~3 秒）→ 回"现在发吧"
③ 发文件（send file）→ 字节流进 1KB 环 → poll 批量喂流式引擎 → 入库 → 自动复位
```

**先分清两条串口路径**（非常容易混）：

| | 串口 OTA | 云端/WiFi OTA |
|---|---|---|
| 物理口 | **USART1**（电脑 USB-TTL 直连） | **USART3**（ESP8266 模块） |
| 收数据方式 | 1 字节 1 中断（`HAL_UART_RxCpltCallback`） | DMA 16KB 环 + `PollRx` |
| 中间缓冲 | 1KB `s_ring` | 16KB `s_dma_ring` + 8KB `esp_rx_buf` |
| 数据里有包裹头吗 | **没有**，纯 .bin 字节 | 有，要剥 `+IPD,1,1460:` 和 HTTP 头 |
| 谁喂引擎 | `app_ota_poll` 从 ring 取 | `ipd_feed` 剥完壳直接喂 |

同样是 `ota_stream_feed()`，上游完全不同——**这就是"流式引擎"这个抽象的价值**。

### 【分】四个状态

```c
typedef enum {
    OTA_ST_IDLE = 0,   // 等 "OTA"/"SIZE:"/"GETFW"/"CLOUD"
    OTA_ST_SIZE,       // 正在收 "SIZE:<数字>" 那一行
    OTA_ST_STREAM,     // 收固件字节，进 1KB 环
    OTA_ST_DONE        // 收完了，等按键 'R' 复位（仅 OTA_AUTO_REBOOT=0 时）
} ota_state_t;
```

### 【分】中断侧 `app_ota_on_rx(byte)`——四套匹配器并行

**一个字节同时喂 4 个匹配器**，各记各的进度：

```c
/* "OTA" */    if (b=='O') cmd_match=1; else if (b=='T'&&cmd_match==1) cmd_match=2;
               else if (b=='A'&&cmd_match==2) { cmd_match=0; ev_ready=1; } else cmd_match=0;
/* "GETFW" */  逐字推进 wifi_match，命中置 wifi_req=1
/* "CLOUD" */  逐字推进 cloud_match，命中置 cloud_req=1
/* "SIZE:" */  逐字推进 size_match，遇到 ':' 就切到 OTA_ST_SIZE 状态
```

- 每个匹配器就是**一个小状态机**（0→1→2→3→0），不匹配就清零重新等；
- 命中后**只置标志就 return**——真正的活（擦 Flash、连 WiFi）全在 poll 里干，中断里一条慢指令都没有；
- 代码里 `if (byte=='O') cmd_match=1;` 用的是**重新赋值**不是 `++`，所以连打 "OOOTA" 也能命中（不严格但够用）。

**`OTA_ST_SIZE` 状态**：只收数字（存进 `size_num[12]`，最多 10 位数），遇到 `\r` 或 `\n` 就 `ev_size=1` 并**立刻切到 STREAM**——注释写着"先武装，等 poll 擦完再真正收"。

**`OTA_ST_STREAM` 状态**：`ota_ring_push(byte)` 塞进 1KB 环，**什么都不判断**——因为固件是二进制，不能靠字符判断。

**`OTA_ST_DONE` 状态**：只认 `R`/`r`。

### 【分】主循环侧 `app_ota_poll()`——所有慢操作都在这

按代码顺序五件事：

**① 自动复位（最高优先）**
```c
if (ev_autoreboot) { ev_autoreboot=0; HAL_Delay(2000); NVIC_SystemReset(); }
```
留 2 秒让串口把日志发完（115200 下 2 秒能发 2KB，够打印十几行）。

**② SIZE 行处理——握手的关键三步**
```c
uint32_t sz = strtoul(size_num, NULL, 10);
if (sz == 0 || (sz & 3UL) || sz > OTA_APP_MAX) {   // 三道校验，和一个都不放过
    printf("bad size ..."); ota_state = OTA_ST_IDLE; return;
}
g_ota_stage = 2;  g_ota_percent = 0;
ota_erase_fw_area();        // ← 擦 16 次 64KB = 前 1MB，耗时 2~3 秒
ota_stream_reset();         // 引擎清台
s_stream.active = 1;        // 引擎武装：开始等 8 字节包头
s_ring_r = s_ring_w = 0;    // ★ 清空 ring：擦除期间攒的东西全扔
s_ring_drop = 0;
printf("[OTA] area erased, send ota_package.bin NOW\r\n");
```

`sz & 3` 那个检查：不 4 字节对齐，最后那一笔片内 Flash 写不进去（和 Bootloader 同款）。

**`s_ring_r = s_ring_w = 0` 这行必须懂**：从 `SIZE:` 收完到擦除结束有 2~3 秒，这期间如果人已经开抢跑，字节会被 push 进 1KB 环（满了照丢）。这行把 ring 清零，**避免把那段垃圾当成包头**——因为包头只有 8 字节，错了整个下载就报废。

**③ 批量喂流式引擎**
```c
while ((n = ota_ring_pop(chunk, 512)) > 0)
    ota_stream_feed(chunk, n);
if (s_ring_drop > 0) { printf("ring overflow, dropped %lu"); s_ring_drop = 0; }
```
- **一次最多取 512 字节**：一次 `feed` 512B 会触发 0~1 次 flush（4KB 才落盘），不会长时间占着 CPU；
- `s_ring_drop` 是溢出计数——不为 0 说明 CPU 没跟上，**CRC 最后会兜底报错**，不会悄悄写好一份坏固件。

**④ 收齐判定**
```c
if (s_stream.done) {
    if (ota_stream_finish()) {                       // 验 CRC → 写 12B flag
#if OTA_AUTO_REBOOT
        ev_autoreboot = 1;                           // 下一圈自动复位
#else
        ota_state = OTA_ST_DONE;                     // 等人敲 'R'
#endif
    } else { ota_state = OTA_ST_IDLE; g_ota_stage = 0; }   // 失败：什么都不写，可以重来
}
else if (s_stream.bad) { ota_state = OTA_ST_IDLE; g_ota_stage = 0; }  // 包头非法：立刻回 IDLE
```

**⑤ 另外三个命令入口**
```c
if (wifi_req)  { wifi_req=0;  app_ota_wifi_run();  }   // GETFW → 局域网 HTTP
if (cloud_req) { cloud_req=0; app_ota_cloud_run(); }   // CLOUD → OneNET
```

### 【分】1KB 环够不够？

```
115200bps ≈ 11.5 KB/s
1KB ÷ 11.5KB/s ≈ 89 ms
```

`app_ota_poll()` 在 `mainTask` 里每 5ms 调一次，名义上每次只需装 57 字节。给 1KB 是留了约 17 倍余量（挡住 printf 卡顿、Flash 写页等待等抖动）。

**但 89ms 和 16KB 环的 350ms 不是一个量级**——原因：串口 OTA 是**人手动触发**的，此时业务基本静止；WiFi 下载则随时可能被 GUI/写 Flash 打断，所以那边的环必须大得多。

### 【总】三句话

1. **中断只做字符匹配 + 入环**（微秒级），**擦除/写 Flash/校验全在 poll**——上下半部思想第三次出现；
2. **SIZE 握手 = 把最慢的动作（擦 2~3 秒）安排在数据流开始之前**，否则这 2~3 秒里涌来的 30KB 无从安放；
3. **包头最脆弱**：它是 8 字节、错一个就全废，所以擦除后必须 `s_ring_r=s_ring_w=0` 清干净，宁可让用户重发，也不吃垃圾。

### 附：为什么这条通道不能省

云端 OTA 依赖：WiFi 能连上、路由器正常、OneNET 可达、token 有效。任何一环坏了，设备就永远升不了级——**变砖风险的唯一出口就是这条最原始的串口线**。所以哪怕它土，也必须留着。

---

## 细读 2·补：finish() 结尾五行的含义

```c
#if OTA_AUTO_REBOOT
printf("[OTA] DONE. flag set. Auto reboot in 2s ...\r\n");
#else
printf("[OTA] DONE. flag set. Send 'R' to reboot and upgrade.\r\n");
#endif
g_ota_stage = 3;        // GUI 状态：3=下载完成
ota_stream_reset();     // 引擎清台，随时可接下一次下载
return 1;               // 告诉调用者"成功"
```

**① `#if OTA_AUTO_REBOOT`——编译期二选一**

`app_config.h:35` 里 `#define OTA_AUTO_REBOOT 1`：**1 = 收齐入库后 2 秒自动复位**（无人值守，云端/局域网升级全靠它）；0 = 停在 `OTA_ST_DONE` 等串口敲 `R`（调试用，方便看最后几行日志）。改行为只动这一个宏。

两条路径对应细读 2 的第 ④ 步：`return 1` → poll 里 `ev_autoreboot = 1`（自动）或 `ota_state = OTA_ST_DONE`（手动）。

**② `g_ota_stage = 3`——GUI 是怎么知道的**

```c
volatile uint8_t g_ota_stage   = 0;   // 0空闲 1检查任务 2下载中 3完成（otaTask 写）
volatile uint8_t g_ota_percent = 0;   // 0~100（进度条用）
```

- 这两个是**全局 volatile 小变量**，otaTask 写、guiTask 每 250ms 读——13 笔记"只有 guiTask 能碰 LVGL 对象"的数据通路就在这：**任务间不直接调用，靠小变量 + 拉模型**；
- 单字节读写天然原子，所以**不用加锁**（13 笔记说过的"原子小变量无需加锁"注释就在定义处）；
- 对外只暴露一个只读接口：

```c
void app_ota_gui_status(uint8_t *stage, uint8_t *percent) {
    if (stage)   *stage   = g_ota_stage;
    if (percent) *percent = g_ota_percent;
}
```

app_gui.c:555 每 250ms 调它 → 升级页的状态文案（"空闲/检查中/下载中 xx%/完成"）就活了。

**③ `ota_stream_reset()`——引擎归零**

got/wbuf_cnt/hdr_cnt 全清、crc_calc 回 0xFFFFFFFF。不清的话下次下载会从"上一轮的一半"接着算，必错。

**④ `return 1`——成败的合同**

调用者（poll 的第 ④ 步、cloud_run 的收尾）只看返回值：1=可以走"复位/关单"分支；0=失败，回 IDLE，flag 不写。**成功与否的全部决策都压缩在这一个返回值里**。

---

## 细读 3：云端通道（cloud_run + http_send_and_collect + cleanup，约 350 行）

### 【总】

**云端 OTA 的总入口 `app_ota_cloud_run()`**：一条流水线把"查任务→下载→入库→关单"全部串起来。核心工作量在三处：**6 步 HTTP 动作序列**、**1 个下载循环**、**1 个收尾函数**。

```
ota_task（睡在事件组上）──BIT0──> app_ota_cloud_run()
                                     │ 6 步 HTTP
                                     ↓
                       ota_http_send_and_collect()  ← 下载循环（3 次重试）
                                     ↓ 成功
                       ota_link_cleanup() 排干残余 → 上报关单 → 自动复位
```

### 【分】① otaTask + 事件组（8 笔记的兑现）

```c
static void ota_task(void *argument)
{
    for (;;) {
        osEventFlagsWait(s_ota_ev, EV_MQTT_YIELD, osFlagsWaitAny, osWaitForever); // 睡
        app_ota_cloud_run();                                   // 干活
        osEventFlagsSet(s_ota_ev, EV_OTA_DONE);                // 报告完成
    }
}
```

- **BIT0 = MQTT 让位**（`app_ota_request_slot`），**BIT1 = OTA 干完**（`app_ota_wait_done` 等 90s）；
- 平时 osWaitForever 睡着，**CPU 占用 0**；
- 为什么让位：共用一个 ESP8266，同一时刻只能有一个发送者。

### 【分】② cloud_run 六步走

| 步 | 动作 | 为什么要这一步 |
|---|---|---|
| 0 | `CIPSERVER=0` 关 AP 服务器（有 `esp_ap_server_open` 标志防重复发） | 上云必须 STA 模式；链路存在时模块会拒 `CIPMUX`（link is builded），所以只关不重配 |
| 1 | `CWMODE=1` + `CIFSR` 查 IP；**IP=0.0.0.0 才发 `CWJAP`** | 已入网就跳过耗时的重新关联（3~20s）；刚切 STA 必是 0.0.0.0 |
| 2 | `CIPSTART=1,"TCP","iot-api.heclouds.com",80` 连 OTA 服务器 | 域名由模块解析，走**链路 1** |
| 3 | `POST /fuse-ota/{pid}/{dev}/version` 上报当前版本 | 让平台知道"我是 V1.0"；`cloud_http_json` 三步走（StashRx → CIPSEND 等 `>` → SendRaw 等 SEND OK） |
| 4 | **重连** + `GET /check?type=1&version=V1.0` 查任务 | 上一步 `Connection: close`，服务器答完就断，必须重连；没任务回 `not exist` 直接收工；有任务解析出 `tid`/`size`/`target` |
| 5 | **再重连** + `GET /{tid}/download` → `ota_http_send_and_collect()`（最多 3 次） | 真正下载，细节见下 |
| 6 | 下载成功后 `POST /version` 上报 `target_ver`（V2.0） | **趁复位前告诉平台"我升完了"，任务才被标成成功（关单）** |

**两个容易被问的细节**：

- **`target_ver` 必须在查完任务立刻拷走**——`esp_rx_buf` 是全局共享缓冲，后面任何一条 AT 命令都会把它覆盖，注释写得很明白；
- **步 3、4、5 之间反复重连**不是 bug：每次请求头都带 `Connection: close`，HTTP 短连接，一问一答就断。代价是多花几秒（3 次 CIPSTART），换来服务器实现简单。

### 【分】③ 下载循环 `ota_http_send_and_collect()`

**开工三件事（顺序不能换）**：`ota_erase_fw_area()`（擦 1MB，2~3s）→ `ota_stream_reset()` → `s_stream.active=1`。**擦除必须在 GET 之前**——擦的 2~3 秒里链路上不能有数据，否则模块 2KB 接收缓冲必溢出（15 笔记"最容易踩的两个顺序问题"第一条）。

**发送**：StashRx（保全刚到的 MQTT 数据）→ `AT+CIPSEND=1,<len>` → 等 `>` → `SendRaw` 原样发 → 等 `SEND OK`。10 笔记"三步走"原样照搬。

**收数据主循环**（每圈）：

```c
ESP8266_PollRx();                    // DMA 环 → esp_rx_buf（先排水）
__disable_irq();
memcpy(tmp, esp_rx_buf, n);          // 关中断快照到 tmp（CCM 8KB）
esp_rx_len = 0;
__enable_irq();

if (esp_rx_overflow) → 本轮作废重试  // 上层缓冲溢出=铁定丢字节，别干等 30s
for (i...) if (ipd_feed(tmp[i])) done=1;   // 逐字节剥 +IPD/HTTP 头 → 喂引擎
```

四个值得记住的检查：

1. **Content-Length 交叉验证**：HTTP 头解析完第一件事，取服务器声明的长度，和 `s_stream.size + 8`（固件 + 包头）比对——对不上 = 平台截断或给了 404 页，立刻知道；
2. **每 16KB 打一个点**：280KB 的下载要一两分钟，没输出像死机；
3. **30 秒静默超时**（注释解释了为什么不是 6s：CDN 中途停顿可能超 6s，误判就断流）；
4. `osDelay(1)`——收数据也是循环里让出 CPU。

**失败诊断三分支**（else 路径）：

| 现象 | 诊断 |
|---|---|
| `http_hdr` 里没有 " 200 " | 服务器给了错误页：查 URL/文件名 |
| `s_stream.bad` | 8 字节包头非法 |
| 都不是但没收齐 | `incomplete (x/y)`：网络中断，重试 |

### 【分】④ 收尾 `ota_link_cleanup()`——修"假离线"的那刀

实测 2026-10-27 踩过：下载不完整时模块还在吐链路 1 的残余 +IPD，**不排干的话，后续所有 AT 应答都被数据流淹没** → CIPSEND 全部等不到 `>` → MQTT 心跳全挂 → 平台显示设备离线。

三步收尾：

```c
for (;;) {
    ESP8266_StashRx();  TakeStash(sink);   // 取出即丢（这里的数据是垃圾，不用保全）
    有残余 → 刷新计时; 静默 1 秒 → 干净
    8 秒兜底
}
ipd_reset();                               // +IPD 状态机复位
CIPCLOSE=1                                 // 关链路 1
AT 探活 → 不通就大声报警（MQTT 侧按失联逻辑自愈）
```

注意和 StashRx 的原始用途区分：**下载残余是真垃圾，取出即丢；MQTT 下行是要保全的**——同一个机制，两种处置，看数据是谁的。

### 【分】⑤ 局域网通道（GETFW）一句话

`app_ota_wifi_run()` 和云端**共用** `ota_http_send_and_collect()`，只是 URL 换成局域网 HTTP 服务器的路径——同一段下载代码服务两种场景，这就是抽公共函数的回报。

### 【总】收口

1. **cloud_run 是"流程编排"**：6 步 HTTP 各有理由（省时/防覆盖/关单），没有一步是随意的；
2. **下载循环是"防御总集"**：Content-Length 交叉验证、溢出即弃、30s 静默、3 次重试、CRC 终审——五道防线没有一道能省；
3. **cleanup 是血的教训**：不排残余 = 假离线，这条注释里写着"实测 2026-10-27 踩过"；
4. 至此 `app_ota.c` 全部读完——**全项目需要看懂的文件 100% 覆盖**。

---

## 自测

1. 为什么擦除放在"收到 SIZE 之后、数据流开始之前"？
2. 流式方案为什么不需要大块 RAM？写 W25Q 速度 85KB/s vs 串口 11.5KB/s，这个富余是干嘛用的？
3. CRC 是"收完再算"还是"边收边算"？最终以谁的校验为准？
4. `app_ota_on_rx` 在中断里跑，它为什么敢直接调它？
5. OTA 下载期间云端下发了一条控灯命令，它是怎么不丢的？
