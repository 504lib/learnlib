# protocol

轻量串口帧协议库（v2），适合嵌入式串口通信。内置环形缓冲队列，支持 **SEQ 序号、CRC-32、ACK 超时重传（重传保持相同 SEQ）、解析阶段看门狗、接收去重**，可选自定义队列。

## 功能特性

- **固定帧格式**：帧头 2B / 类型 1B / 序号 1B / 长度 1B / 载荷 N 字节 / CRC-32 4B / 帧尾 2B
- **CRC-32**：CRC-32/ISO-HDLC（Ethernet/zlib），覆盖帧头到载荷末尾，大端发送
- **SEQ 序号**：发送自动递增；`Uart_Protocol_Transmit_Frame_Seq()` 支持指定序号（端到端透传请求）
- **ACK / 超时重传**：ACK 回显被确认帧的 CMD 与 SEQ，重传使用同一帧（相同 SEQ）；超时回调带 type 和 seq
- **接收去重**：相邻重复帧（相同 CMD+SEQ）不重复回调业务，但会重新回复 ACK
- **解析看门狗**：非 IDLE 状态超时自动复位，防止残缺帧串帧
- **内置队列**：开箱即用，容量由 `UART_PROTOCOL_RX_QUEUE_CAPACITY` 指定（默认 64）
- **自定义队列**：通过 `Uart_Protocol_Register_CustomQueue()` 切换
- **大端序序列化工具**：`uint32_t` / `int16_t` / `float` 的 BE 编解码；共享 CRC-32 实现 `crc32.c/h`

## 帧格式（v2）

```
[H1][H2][CMD][SEQ][LEN][PAYLOAD...][CRC0][CRC1][CRC2][CRC3][T1][T2]
```

| 字段 | 偏移 | 大小 | 说明 |
|------|------|------|------|
| H1 / H2 | 0 | 2B | 帧头，可自定义 |
| CMD | 2 | 1B | 帧类型（0xFF 保留为 ACK 帧） |
| SEQ | 3 | 1B | 帧序号，0~255 循环 |
| LEN | 4 | 1B | 载荷字节数 |
| PAYLOAD | 5 | N | 数据载荷 |
| CRC0..3 | 5+N | 4B | CRC-32 大端，覆盖 H1..PAYLOAD 末尾 |
| T1 / T2 | 9+N | 2B | 帧尾，可自定义 |

- 帧开销：`UART_PROTOCOL_FRAME_OVERHEAD = 11` 字节；
- 最大载荷：`UART_PROTOCOL_FRAME_BUFFER_LEN - 11`（默认缓冲 40 → 最大载荷 29 字节）；
- ACK 帧：`CMD=0xFF`，`SEQ` 回显被确认帧的 SEQ，`PAYLOAD=[acked_cmd, result]`（2 字节）；
- CRC-32 参数：poly `0x04C11DB7`（反射 `0xEDB88320`），init `0xFFFFFFFF`，refin/refout true，xorout `0xFFFFFFFF`；测试向量 `"123456789"` → `0xCBF43926`。

## 快速开始

```c
#include "protocol.h"

/* 1. 声明协议实例 */
UART_protocol_t proto;

/* 2. 提供发送函数 */
bool my_tx(const uint8_t* data, uint16_t len) {
    return HAL_UART_Transmit(&huart, (uint8_t*)data, len, 100) == HAL_OK;
}

/* 3. 帧接收回调（带 SEQ） */
void on_frame(uint8_t type, uint8_t seq, const uint8_t* payload, uint16_t len) {
    if (type == 0x10 && len >= 2)
        int16_t val = rd_i16_be(payload);
}

/* 4. 初始化（必选参数） */
Uart_Protocol_Init(&proto, &(Uart_Protocol_FunctionsParameters){
    .Head_Tial_Frame_struct = { .Headerframe1 = 0xAA, .Headerframe2 = 0x55,
                                .Tailframe1 = 0x0D, .Tailframe2 = 0x0A },
    .transmit_function = my_tx,
    .frame_received_handler = on_frame,
});

/* 5. 按需注册 ACK（可选） */
Uart_Protocol_Register_ACK(&proto, &(Uart_Protocol_ACKFunctionsParameters){
    .GetTick = HAL_GetTick,
    .timeout_handler = my_timeout_handler,   /* void handler(uint8_t type, uint8_t seq) */
});

/* 6. 按需注册解析看门狗（可选） */
Uart_Protocol_Register_Parse_WatchDog(&proto, HAL_GetTick, 200);

/* 7. UART 接收回调里喂数据 */
void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *h, uint16_t size) {
    Uart_Protocol_ProcessReceivedDataBuffer(&proto, rx_buf, size);
}

/* 8. 主循环轮询 */
while (1) {
    Uart_Protocol_Loop(&proto);
}
```

## API 参考

### 核心

| 函数 | 说明 |
|------|------|
| `Uart_Protocol_Init(instance, required)` | 初始化协议实例（帧头尾、发送回调、接收回调） |
| `Uart_Protocol_Loop(instance)` | 主循环：看门狗检查 → ACK 超时检查 → 从队列取 1 字节解析 |
| `Uart_Protocol_Transmit_Frame(instance, payload, type, len)` | 组帧并发送，SEQ 自动递增 |
| `Uart_Protocol_Transmit_Frame_Seq(instance, payload, type, len, seq)` | 使用指定 SEQ 发送（端到端透传请求） |

### 数据接收

| 函数 | 说明 |
|------|------|
| `Uart_Protocol_ProcessReceivedData8bit(instance, byte)` | 单字节入队 |
| `Uart_Protocol_ProcessReceivedDataBuffer(instance, data, len)` | 批量入队 |

### 可选功能注册

| 函数 | 说明 |
|------|------|
| `Uart_Protocol_Register_ACK(instance, param)` | 开启 ACK 机制：收到数据帧自动回复 ACK，发送后等 ACK 超时重传 |
| `Uart_Protocol_Register_Parse_WatchDog(instance, get_tick, timeout_ms)` | 开启解析看门狗：同一解析状态超时自动复位 |
| `Uart_Protocol_Register_CustomQueue(instance, queue_ops)` | 替换内置队列为用户自定义队列 |

### 序列化工具

| 函数 | 说明 |
|------|------|
| `rd_u32_be(p)` / `wr_u32_be(p, v)` | uint32_t 大端 ↔ 本机 |
| `rd_i16_be(p)` / `wr_i16_be(p, v)` | int16_t 大端 ↔ 本机 |
| `rd_f32_be(p)` / `wr_f32_be(p, f)` | float 大端 ↔ 本机 |
| `crc32_calc(data, len)` / `crc32_begin/update/final` | CRC-32/ISO-HDLC（`crc32.h`） |

## 自定义队列

默认使用内置环形队列。如需自定义：

```c
Uart_Protocol_Register_CustomQueue(&proto, (Queue_Operations){
    .instance = &my_queue,
    .push = my_queue_push,
    .pop = my_queue_pop,
});
```

## 配置宏

在 `#include "protocol.h"` 前定义：

| 宏 | 默认值 | 说明 |
|----|--------|------|
| `UART_PROTOCOL_FRAME_BUFFER_LEN` | 40 | 整帧缓冲区大小（含帧头帧尾 CRC），需大于 11 |
| `UART_PROTOCOL_RX_QUEUE_CAPACITY` | 64 | 内置接收队列容量，需 >= 帧缓冲长度且 <= `STATIC_QUEUE_MAX_CAPACITY` |
| `STATIC_QUEUE_MAX_CAPACITY` | 64 | 静态队列库允许的最大容量 |
| `NO_LOG_ASSERT` | — | 定义后禁用断言 |

## 构建与测试

```bash
cmake -S . -B build -G Ninja -DPROTOCOL_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/protocol_test
```

测试覆盖：CRC-32 测试向量、正常收发、CRC 错误丢弃、超长长度恢复、最大长度载荷、自动/指定 SEQ、ACK 回显 SEQ、ACK 超时重传同帧、超时回调、重复帧只回调一次并重发 ACK、过期 ACK 忽略、解析看门狗、噪声/粘包、ACK 类型保留、停等窗口等待期间拒绝新帧。

## 注意事项

- ACK 帧类型固定为 `0xFF`，用户帧请避免使用
- `Register_Parse_WatchDog` 超时值建议 100~400ms，太短可能误复位慢速 payload
- `Uart_Protocol_Loop` 每次只处理 1 字节，不要在中断里调它
- 接收回调中调用 `ProcessReceivedDataBuffer` 后，主循环 `Loop` 会自动消费
- 协议层只对**相邻重复帧**去重（单次只有一个未确认帧的链路模型）；如果业务需要跨多帧窗口去重，请在业务层再按 `(cmd, seq)` 记录

## 许可证

以仓库根目录许可证为准。
