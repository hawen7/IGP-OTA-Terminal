# 15 · OTA 全链路：从一个 .bin 到新程序跑起来

> 本文只讲**数据怎么流动**，不讲代码细节。把整条链路切成 6 段，每段说清"数据在哪、谁搬、多快、会出什么错"。

## 全景图

```
【A 你电脑】Keil 编译 → app.bin
      ↓ make_ota_pkg.py 加 8 字节包头 → ota_package.bin（约 280KB）
      ↓ 浏览器上传
【B OneNET 云】文件服务硬盘（iot-api.heclouds.com）
      ↓ 你点"创建升级任务" → 平台生成 tid，绑定版本号 target（如 V2.0）
      ↓ 设备每 60s 主动 GET /check 问一次
【C 设备发现任务】拿到 tid / size / target
      ↓ AT+CIPSTART 链路1 → GET /{tid}/download
【D 网络传输】TCP 段 1460B → 路由器 → 2.4G WiFi → ESP8266
      ↓ +IPD 包裹 → USART3 → DMA → 16KB 环 → 8KB 缓冲 → 剥包 → 4KB 块
【E W25Q128 仓库】0x000000 flag + 0x001000 起固件（边收边写边算 CRC）
      ↓ 收齐 → CRC 比对 → 写 12B flag → 复位
【F Bootloader】读 flag → 验 CRC → 擦 App 区 → 4KB 搬运 → 复查 → 跳转
      ↓
【G 新 App 运行】0x08008000 起跑，版本 V2.0
```

## A 段：打包（PC 侧，一次性）

```python
# make_ota_pkg.py 做的事
header = struct.pack('<II', len(app_bin), crc32(app_bin))   # 8 字节
ota_package.bin = header + app_bin
```

- **为什么要包头**：设备要在"还没收完"的时候就知道该收多少、算出来的 CRC 对不对——这是流式的前提；
- **CRC 用 zlib 版（CRC-32/ISO-HDLC）**：和 Bootloader 逐位算法、MCU 端 `ota_crc_step` 三者一致，这一点在 03 笔记里推过。

## B 段：云端

| 项 | 值 |
|---|---|
| 主机 | `iot-api.heclouds.com`（`OTA_CLOUD_HOST`，明文 HTTP over TCP） |
| 鉴权 | `Authorization: <OTA_CLOUD_TOKEN>` 请求头 |
| 任务字段 | `tid`（任务号）、`size`（文件字节数）、`target`（目标版本号） |
| 关键认知 | **云端不推送**，只是把文件挂在服务器上等人来取 |

## C 段：设备发现任务（每 60 秒一次）

```
app_mqtt.c 4.5 节（OTA_AUTO_CHECK_MS=60000）
  → app_ota_request_slot()      事件组 BIT0
  → ota_task 醒 → app_ota_cloud_run()
      ① CWMODE=1 切 STA（2.4G）
      ② CWJAP 连路由器（已入网则跳过，省 3~20s）
      ③ CIPSTART=1 TCP → iot-api.heclouds.com
      ④ POST /fuse-ota/{pid}/{dev}/version     上报 V1.0
      ⑤ 重连（Connection: close）
      ⑥ GET  /fuse-ota/{pid}/{dev}/check?type=1&version=V1.0
            → 没有任务回 "not exist" → 收工
            → 有任务回 {"tid":..,"size":..,"target":"V2.0"}
```

## D 段：下载（数据真正流动的地方）

### D1 请求发出前，先把仓库腾空

```
ota_erase_fw_area()
  JEDEC 自检（0xEF4018 才算通）
  16 次 W25Q128_EraseBlock64K → 0x000000~0x0FFFFF 全变 0xFF   ← 2~3 秒
```

**顺序不能反**：擦除期间链路上不能有任何数据，否则模块那 2KB 接收缓冲必溢出。所以"先擦、后发 GET"。

### D2 数据经过的 10 站

| # | 位置 | 形态 | 谁搬 | 容量/速率 |
|---|---|---|---|---|
| 1 | OneNET 服务器 | 文件 → TCP 段 | 服务器 TCP 栈 | 每段 ≤1460B（MSS） |
| 2 | 路由器 → 2.4G 空口 | 802.11 帧 | 路由器/WiFi | — |
| 3 | ESP8266 内部 | 重组回 TCP 字节流 | 模块 TCP/IP 栈 | 模块 RAM 只几 KB，**必须及时取走** |
| 4 | 模块 USART3 TX | `+IPD,1,1460:<数据>` 串行比特 | 模块 | 460800 bps ≈ 46KB/s（实际转发上限约 11.5KB/s） |
| 5 | STM32 USART3 DR | 1 字节（87μs 就被覆盖） | 串口外设 | 门，不是仓库 |
| 6 | **DMA1_Stream1(Ch4)** | 循环搬进环 | **硬件 DMA** | 零 CPU |
| 7 | `s_dma_ring[16384]`（主 SRAM） | 环形缓冲 | — | 42KB/s 下可容忍 350ms 不取 |
| 8 | `esp_rx_buf[8192]`（CCM） | 线性缓冲 | CPU `PollRx()`，每 1ms | 再容忍 175ms，合计约 0.5s |
| 9 | `tmp[8192]`（CCM） | 关中断快照 | CPU `memcpy` | 拷完立刻 `esp_rx_len=0` |
| 10 | `ipd_feed()` 输出 | **纯固件字节** | CPU 状态机 | 剥 `+IPD,1,1460:` 头 + 剥 HTTP 头 |

第 10 站做了两层剥壳：

```
+IPD,1,1460:HTTP/1.1 200 OK\r\nContent-Length: 280916\r\n...\r\n\r\n[8字节包头][固件...]
└─ ipd_feed 剥第一层 ─┘└──────── http_hdr 攒到空行 ────────┘└─ 从这里开始才算 body ─┘
```

顺便做两件校验：`Content-Length` 必须等于 `固件大小+8`（不等说明平台截断/给了错误页）；HTTP 状态必须是 200（否则 body 是 404 页面，包头校验立刻失败）。

### D3 落地：4KB 攒批 + 256B 页写

```
body 字节 → wbuf[4096]（顺便逐位更新 CRC）
         → 满 4KB → W25Q128_BufferWrite(0x001000+got, wbuf, n)
                 → 内部拆成 256B 页 → 每页：WREN(0x06) → 0x02+24位地址 → 数据 → CS高 → WaitBusy
         → g_ota_percent = got*100/size  （GUI 进度条）
```

速度账：串口最多送来 11.5KB/s，写 W25Q 能到约 85KB/s——**写永远追得上收**，所以 4KB 缓冲不会被撑爆。

## E 段：收齐 → 写 flag → 复位

```
s_stream.done（got == size）
  → crc = crc_calc ^ 0xFFFFFFFF  与包头 crc_want 比
      不等 → 打印 CRC FAIL → 重置 → 下次 60s 再来（旧 App 没动过，继续跑）
      相等 → EraseSector(0x000000) → 写 12 字节：
             [0..3] "OTA1"  [4..7] size  [8..11] crc32
  → 上报 target 版本给平台（POST /version，平台把任务标"升级成功"= 关单）
  → ev_autoreboot=1 → HAL_Delay(2000) → NVIC_SystemReset()
```

**为什么先写货再写单**：flag 是 Bootloader 的行动指令。货没到齐就写单，Bootloader 会去搬一堆垃圾。

## F 段：Bootloader 接手（复位后）

```
① 读 W25Q 0x000000 的 12 字节 → magic == "OTA1"？
② size 检查：≠0、4 字节对齐、≤864KB
③ 验货：w25q_crc32(0x001000, size) == flag.crc   ← 不通过就什么都不碰
④ 擦片内 Flash sector2~10（0x08008000~0x080DFFFF，9 个扇区，10s+）
⑤ 4KB 一块：w25q_read → flash_write_app，直到 size
⑥ 复查：直接指针读 0x08008000 起算 CRC（XIP，不用 SPI）
⑦ 通过 → 擦 W25Q 扇区0（撕单）→ 失败 → 故意保留 flag，下次开机重搬
⑧ jump_to_app：读 0x08008000 头两字（SP/PC）→ 关中断 → DeInit → VTOR → MSP → 跳
```

## G 段：新 App 起跑

`Reset_Handler → SystemInit → __main（拷 .data/清 .bss）→ main() → app_init() → osKernelStart()`
首次 MQTT CONNECT 上报的是新版本号（因为发版时改过 `OTA_DEV_VERSION`），平台显示 V2.0 在线，全流程闭环。

## 数据形态变化总表

```
硬盘文件(.bin 280KB)
  → TCP 段(1460B)        ← 网络层切
  → +IPD 文本包裹         ← 模块翻译
  → 串口字节流            ← 物理层串行
  → 16KB 环里的字节       ← DMA
  → 8KB 缓冲里的字节      ← CPU 排水
  → 4KB wbuf 块           ← 攒批
  → 256B 页               ← W25Q 硬件页
  → W25Q 存储单元（0/1）  ← 真正落库
  → 4KB 块                ← Bootloader 读取
  → 片内 Flash 字(32位)   ← 编程单位
  → CPU 指令              ← 最终形态
```

## 每个环节的失败后果

| 环节 | 失败表现 | 兜底 |
|---|---|---|
| WiFi 断 | 下载卡住 30s 无数据 | 放弃本轮，3 次重试，下次 60s 再来 |
| 模块缓冲溢出 | 收到 `esp_rx_overflow` | 立刻中断本轮，重下 |
| 上位缓冲丢字节 | +IPD 失步、包头条数对不上 | `s_stream.bad` / CRC 不等 → 重下 |
| 平台给了 404 页 | Content-Length 不匹配、包头非法 | 打印"reply is not 200"，重下 |
| 写 W25Q 失败 | WaitBusy 500ms 超时 | 打印 status，CRC 最终对不上 → 不写 flag |
| 收齐后断电 | flag 未写 | 开机 Bootloader 看不到单，旧 App 照跑 |
| 搬运中断电 | App 区半新半旧 | flag 还在 → 下次开机重验重搬（自愈） |
| 搬运后复查失败 | 校验不过 | 故意不清 flag，下次再来 |

## 自测

1. 为什么"擦 1MB"要放在发 GET 之前，而不是收到数据之后？
2. 数据从服务器到 W25Q，一共有几处"缓冲"？各自多大、为什么需要这么多层？
3. 8 字节包头里的 size 和 HTTP 头的 Content-Length 有什么关系？两者对不上说明什么？
4. 整个链路里，哪一段完全不需要 CPU？其余段的 CPU 分别在干什么？
5. 如果下载到 90% 断电，下次开机设备会怎样？
