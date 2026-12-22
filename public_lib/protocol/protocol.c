#include "protocol.h"
#include "crc32.h"

#define DEFAULT_TIMEOUT_THRESHOLD_MS        200u
#define DEFALUT_TIMEOUT_MAX_RETRY_TIMES     3u
#define UART_PROTOCOL_FRAME_OVERHEAD        11u
#define UART_PROTOCOL_PAYLOAD_OFFSET        5u
#define UART_PROTOCOL_MAX_PAYLOAD_SIZE      (UART_PROTOCOL_FRAME_BUFFER_LEN - UART_PROTOCOL_FRAME_OVERHEAD)

#if UART_PROTOCOL_FRAME_BUFFER_LEN <= UART_PROTOCOL_FRAME_OVERHEAD
#error "UART_PROTOCOL_FRAME_BUFFER_LEN is too small for protocol v2 frame"
#endif

#if UART_PROTOCOL_RX_QUEUE_CAPACITY < UART_PROTOCOL_FRAME_BUFFER_LEN
#error "UART_PROTOCOL_RX_QUEUE_CAPACITY must be at least UART_PROTOCOL_FRAME_BUFFER_LEN"
#endif

#define UART_PROTOCOL_ACK_TYPE              0xFFu   // ACK帧类型定义为0xFF，用户应避免使用此类型作为普通数据帧类型

typedef enum
{
    isNone = 0,
    isInitialized = (1 << 0),                 // 协议库是否已初始化
    isEnableAck =   (1 << 1),                 // 是否启用ACK机制
    isWatingForAck = (1 << 2),                // 是否正在等待数据帧的ACK
    isEnableParseWatchDog = (1 << 3),         // 是否使能阶段看门狗
    isCustomQueue = (1 << 4),                 // 是否使用用户自定义队列
} Flag_Type;

typedef enum
{
    UART_protocol_WaitingHeader1 = 0,          // 等待帧头一
    UART_protocol_WaitingHeader2,              // 等待帧头二
    UART_protocol_WaitingType,                 // 等待帧类型
    UART_protocol_WaitingSeq,                  // 等待帧序号
    UART_protocol_WaitingLength,               // 等待帧长度
    UART_protocol_ReceivingPayload,            // 正在接收数据载荷
    UART_protocol_WaitingCrc1,                 // 等待 CRC 字节 1（最高字节）
    UART_protocol_WaitingCrc2,                 // 等待 CRC 字节 2
    UART_protocol_WaitingCrc3,                 // 等待 CRC 字节 3
    UART_protocol_WaitingCrc4,                 // 等待 CRC 字节 4（最低字节）
    UART_protocol_WaitingTail1,                // 等待帧尾一
    UART_protocol_WaitingTail2,                // 等待帧尾二
} Frame_Process_Type;

typedef bool (*Uart_Protocol_Analysis_hander)(UART_protocol_t* protocol_instance, uint8_t data);

/* ========================================================================
 *  前向声明
 * ======================================================================== */
static bool __Uart_Protocol_TransmitRawData(UART_protocol_t* protocol_instance, const uint8_t* data, uint16_t len);
static bool Uart_Protocol_TransmitData(UART_protocol_t* protocol_instance, const uint8_t* data, uint8_t type, uint8_t len, uint8_t seq);
static bool Uart_Protocol_TransmitAck(UART_protocol_t* protocol_instance, uint8_t acked_cmd, uint8_t seq, uint8_t result);
static void __Uart_Protocol_StopWaitingForAck(UART_protocol_t* protocol_instance);

/* ========================================================================
 *  Section 1 — 纯工具函数（不访问 protocol_instance，无副作用）
 * ======================================================================== */

uint32_t rd_u32_be(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

int16_t rd_i16_be(const uint8_t* p)
{
    return (int16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

void wr_u32_be(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8)  & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

void wr_i16_be(uint8_t* p, int16_t v)
{
    uint16_t u = (uint16_t)v;
    p[0] = (uint8_t)((u >> 8) & 0xFF);
    p[1] = (uint8_t)(u & 0xFF);
}

float rd_f32_be(const uint8_t* p)
{
    uint32_t u = rd_u32_be(p);
    float f;
    memcpy(&f, &u, sizeof(u));
    return f;
}

void wr_f32_be(uint8_t* p, float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    wr_u32_be(p, u);
}

/* ========================================================================
 *  Section 2 — 标志位操作 & 参数校验
 * ======================================================================== */

static inline void __Uart_Protocol_WriteBitFlag(UART_protocol_t* protocol_instance, Flag_Type flag, bool value)
{
    if (value)
    {
        protocol_instance->flags |= (uint32_t)flag;
    }
    else
    {
        protocol_instance->flags &= (uint32_t)~flag;
    }
}

static inline bool __Uart_Protocol_ReadBitFlag(const UART_protocol_t* protocol_instance, Flag_Type flag)
{
    return (protocol_instance->flags & (uint32_t)flag) != 0;
}

static inline Frame_Process_Type __Uart_Protocol_ReadCurrentState(const UART_protocol_t* protocol_instance)
{
    return (Frame_Process_Type)protocol_instance->parse_state;
}

static inline bool __Uart_Protocol_IsInitialized(UART_protocol_t* protocol_instance)
{
    return (protocol_instance->flags & (uint32_t)isInitialized) != 0;
}

static inline bool __Uart_Protocol_Check_isNULLPointer(const void* pointer)
{
    return pointer == NULL;
}

static inline bool __Uart_Protocol_Check_isFatalInputRequiredParameters(Uart_Protocol_FunctionsParameters params)
{
    if (params.Head_Tial_Frame_struct.Headerframe1 == 0 &&
        params.Head_Tial_Frame_struct.Headerframe2 == 0 &&
        params.Head_Tial_Frame_struct.Tailframe1 == 0 &&
        params.Head_Tial_Frame_struct.Tailframe2 == 0)
    {
        LOG_FATAL("Frame structure parameters are all zero. Initialization failed.");
        return true;
    }

    if (!params.transmit_function)
    {
        LOG_FATAL("Transmit function pointer is NULL. Initialization failed.");
        return true;
    }
    if (!params.frame_received_handler)
    {
        LOG_FATAL("Frame received handler pointer is NULL. Initialization failed.");
        return true;
    }
    return false;
}

static inline bool __Uart_Protocol_Check_ACKParameters(Uart_Protocol_ACKFunctionsParameters params)
{
    bool isEnable_ACK = true;
    if (!params.GetTick)
    {
        LOG_INFO("GetTick function pointer is NULL. Time-based features will be disabled.");
        isEnable_ACK = false;
    }
    if (!params.timeout_handler)
    {
        LOG_INFO("Timeout handler function pointer is NULL. Timeout handling will be disabled.");
        isEnable_ACK = false;
    }
    return isEnable_ACK;
}

/* ========================================================================
 *  Section 3 — 解析状态机
 *
 *  [H1][H2][CMD][SEQ][LEN][PAYLOAD...][CRC32 x4][T1][T2]
 * ======================================================================== */

static void __Uart_Protocol_ResetReceiveState(UART_protocol_t* protocol_instance)
{
    protocol_instance->data_len = 0;
    protocol_instance->payload_index = 0;
    protocol_instance->parsing_frame_type = 0;
    protocol_instance->parsing_frame_seq = 0;
    protocol_instance->parse_state = UART_protocol_WaitingHeader1;
}

static bool Uart_Protocol_Analysis_WaitingHeader1(UART_protocol_t* protocol_instance, uint8_t data)
{
    if (protocol_instance->frame_cfg.Headerframe1 != data)
    {
        LOG_DEBUG("Receive exception byte: 0x%02X while waiting for Headerframe1. Ignoring and continuing to wait.", data);
        return false;
    }
    protocol_instance->frame_buf[0] = data;
    protocol_instance->parse_state = UART_protocol_WaitingHeader2;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingHeader2(UART_protocol_t* protocol_instance, uint8_t data)
{
    if (protocol_instance->frame_cfg.Headerframe2 != data)
    {
        LOG_DEBUG("Receive exception byte: 0x%02X while waiting for Headerframe2. Resetting to wait for Headerframe1.", data);
        __Uart_Protocol_ResetReceiveState(protocol_instance);
        return false;
    }
    protocol_instance->frame_buf[1] = data;
    protocol_instance->parse_state = UART_protocol_WaitingType;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingType(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->parsing_frame_type = data;
    protocol_instance->frame_buf[2] = data;
    protocol_instance->parse_state = UART_protocol_WaitingSeq;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingSeq(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->parsing_frame_seq = data;
    protocol_instance->frame_buf[3] = data;
    protocol_instance->parse_state = UART_protocol_WaitingLength;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingLength(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->data_len = (size_t)data;
    if (protocol_instance->data_len > UART_PROTOCOL_MAX_PAYLOAD_SIZE)
    {
        LOG_DEBUG("length byte indicates payload length %zu exceeds maximum. Resetting to wait for Headerframe1.", (size_t)data);
        __Uart_Protocol_ResetReceiveState(protocol_instance);
        return false;
    }

    protocol_instance->frame_buf[4] = data;
    protocol_instance->payload_index = UART_PROTOCOL_PAYLOAD_OFFSET;
    protocol_instance->parse_state =
        (protocol_instance->data_len == 0) ? UART_protocol_WaitingCrc1 : UART_protocol_ReceivingPayload;
    return true;
}

static bool Uart_Protocol_Analysis_ReceivingPayload(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->frame_buf[protocol_instance->payload_index++] = data;
    if (protocol_instance->payload_index >= protocol_instance->data_len + UART_PROTOCOL_PAYLOAD_OFFSET)
    {
        protocol_instance->parse_state = UART_protocol_WaitingCrc1;
    }
    return true;
}

static bool Uart_Protocol_Analysis_WaitingCrc1(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->frame_buf[protocol_instance->payload_index++] = data;
    protocol_instance->parse_state = UART_protocol_WaitingCrc2;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingCrc2(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->frame_buf[protocol_instance->payload_index++] = data;
    protocol_instance->parse_state = UART_protocol_WaitingCrc3;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingCrc3(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->frame_buf[protocol_instance->payload_index++] = data;
    protocol_instance->parse_state = UART_protocol_WaitingCrc4;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingCrc4(UART_protocol_t* protocol_instance, uint8_t data)
{
    protocol_instance->frame_buf[protocol_instance->payload_index++] = data;
    protocol_instance->parse_state = UART_protocol_WaitingTail1;
    return true;
}

static bool Uart_Protocol_Analysis_WaitingTail1(UART_protocol_t* protocol_instance, uint8_t data)
{
    if (protocol_instance->frame_cfg.Tailframe1 != data)
    {
        LOG_DEBUG("Receive exception byte: 0x%02X while waiting for Tailframe1. Resetting to wait for Headerframe1.", data);
        __Uart_Protocol_ResetReceiveState(protocol_instance);
        return false;
    }

    protocol_instance->frame_buf[protocol_instance->payload_index++] = data;
    protocol_instance->parse_state = UART_protocol_WaitingTail2;
    return true;
}

static bool Uart_Protocol_Analysis_DealFrame(UART_protocol_t* protocol_instance)
{
    if (!protocol_instance)
    {
        LOG_FATAL("Protocol instance pointer is NULL. Cannot process frame.");
        return false;
    }

    const uint8_t frame_type = protocol_instance->frame_buf[2];
    const uint8_t frame_seq = protocol_instance->frame_buf[3];
    const uint8_t* payload = &protocol_instance->frame_buf[UART_PROTOCOL_PAYLOAD_OFFSET];
    const uint16_t payload_len = (uint16_t)protocol_instance->data_len;

    if (frame_type == UART_PROTOCOL_ACK_TYPE)
    {
        if (payload_len >= 2u)
        {
            const uint8_t acked_cmd = payload[0];
            const uint8_t result = payload[1];
            if (__Uart_Protocol_ReadBitFlag(protocol_instance, isEnableAck) &&
                __Uart_Protocol_ReadBitFlag(protocol_instance, isWatingForAck) &&
                protocol_instance->ack.pending_type == acked_cmd &&
                protocol_instance->ack.pending_seq == frame_seq)
            {
                protocol_instance->ack.last_result = result;
                __Uart_Protocol_StopWaitingForAck(protocol_instance);
                LOG_DEBUG("Received ACK frame for type=0x%02X seq=%u result=%u. Exiting waiting for ACK state.",
                          acked_cmd, frame_seq, result);
            }
            else
            {
                LOG_DEBUG("Received ACK frame (type=0x%02X seq=%u result=%u) that does not match pending frame. Ignoring.",
                          acked_cmd, frame_seq, result);
            }
        }
        else
        {
            LOG_DEBUG("Received malformed ACK frame (payload length %u). Ignoring.", payload_len);
        }
        return true;
    }

    /* 相邻重复帧：只重新回复 ACK，不再次回调业务层 */
    if (protocol_instance->rx_dedup.valid &&
        protocol_instance->rx_dedup.last_cmd == frame_type &&
        protocol_instance->rx_dedup.last_seq == frame_seq)
    {
        LOG_DEBUG("Duplicate frame type=0x%02X seq=%u. Re-ACK without callback.", frame_type, frame_seq);
        if (__Uart_Protocol_ReadBitFlag(protocol_instance, isEnableAck))
        {
            if (!Uart_Protocol_TransmitAck(protocol_instance, frame_type, frame_seq, 0u))
            {
                LOG_WARN("Failed to re-transmit ACK frame for type 0x%02X seq %u.", frame_type, frame_seq);
            }
        }
        return true;
    }

    protocol_instance->rx_dedup.last_cmd = frame_type;
    protocol_instance->rx_dedup.last_seq = frame_seq;
    protocol_instance->rx_dedup.valid = true;

    if (__Uart_Protocol_ReadBitFlag(protocol_instance, isEnableAck))
    {
        if (!Uart_Protocol_TransmitAck(protocol_instance, frame_type, frame_seq, 0u))
        {
            LOG_WARN("Failed to transmit ACK frame for type 0x%02X seq %u.", frame_type, frame_seq);
        }
    }

    if (protocol_instance->on_frame)
    {
        protocol_instance->on_frame(frame_type, frame_seq, payload, payload_len);
    }
    return true;
}

static bool Uart_Protocol_Analysis_WaitingTail2(UART_protocol_t* protocol_instance, uint8_t data)
{
    if (protocol_instance->frame_cfg.Tailframe2 != data)
    {
        LOG_DEBUG("Receive exception byte: 0x%02X while waiting for Tailframe2. Resetting to wait for Headerframe1.", data);
        __Uart_Protocol_ResetReceiveState(protocol_instance);
        return false;
    }

    protocol_instance->frame_buf[protocol_instance->payload_index++] = data;

    {
        const size_t crc_offset = UART_PROTOCOL_PAYLOAD_OFFSET + protocol_instance->data_len;
        const uint32_t received_crc = rd_u32_be(&protocol_instance->frame_buf[crc_offset]);
        const uint32_t calculated_crc = crc32_calc(protocol_instance->frame_buf, crc_offset);

        if (received_crc == calculated_crc)
        {
            Uart_Protocol_Analysis_DealFrame(protocol_instance);
        }
        else
        {
            LOG_DEBUG("CRC32 mismatch: received 0x%08lX but calculated 0x%08lX. Discarding frame.",
                      (unsigned long)received_crc, (unsigned long)calculated_crc);
        }
    }

    __Uart_Protocol_ResetReceiveState(protocol_instance);
    return true;
}

static const Uart_Protocol_Analysis_hander Uart_Protocol_Analysis_hander_state[UART_protocol_WaitingTail2 + 1] = {
    Uart_Protocol_Analysis_WaitingHeader1,
    Uart_Protocol_Analysis_WaitingHeader2,
    Uart_Protocol_Analysis_WaitingType,
    Uart_Protocol_Analysis_WaitingSeq,
    Uart_Protocol_Analysis_WaitingLength,
    Uart_Protocol_Analysis_ReceivingPayload,
    Uart_Protocol_Analysis_WaitingCrc1,
    Uart_Protocol_Analysis_WaitingCrc2,
    Uart_Protocol_Analysis_WaitingCrc3,
    Uart_Protocol_Analysis_WaitingCrc4,
    Uart_Protocol_Analysis_WaitingTail1,
    Uart_Protocol_Analysis_WaitingTail2,
};

static bool Uart_Protocol_Analysis(UART_protocol_t* protocol_instance)
{
    if (!__Uart_Protocol_IsInitialized(protocol_instance))
    {
        LOG_FATAL("Protocol instance is not initialized. Call Uart_Protocol_Init first.");
        return false;
    }
    uint8_t data;
    bool result = false;
    if (!__Uart_Protocol_ReadBitFlag(protocol_instance, isCustomQueue))
    {
        result = UART_PROTOCOL_QUEUE_POP(&protocol_instance->rx_queue, &data);
    }
    else
    {
        void* queue_instance = protocol_instance->queue.instance;
        result = protocol_instance->queue.pop(queue_instance, &data);
    }
    if (!result)
    {
        return true;
    }
    if (protocol_instance->parse_state > UART_protocol_WaitingTail2)
    {
        LOG_WARN("Unknown frame processing state. Resetting to wait for Headerframe1.");
        __Uart_Protocol_ResetReceiveState(protocol_instance);
        return false;
    }

    return Uart_Protocol_Analysis_hander_state[protocol_instance->parse_state](protocol_instance, data);
}

/* ========================================================================
 *  Section 4 — 公开 API（初始化 & 字节接收）
 * ======================================================================== */

bool Uart_Protocol_Init(UART_protocol_t* protocol_instance, Uart_Protocol_FunctionsParameters RequiredParam)
{
    if (__Uart_Protocol_Check_isNULLPointer((void*)protocol_instance))
    {
        LOG_FATAL("Protocol instance pointer is NULL. Initialization failed.");
        return false;
    }
    if (__Uart_Protocol_Check_isFatalInputRequiredParameters(RequiredParam))
    {
        return false;
    }

    memset(protocol_instance, 0, sizeof(*protocol_instance));

    protocol_instance->parse_state = (uint8_t)UART_protocol_WaitingHeader1;
    protocol_instance->frame_cfg = RequiredParam.Head_Tial_Frame_struct;
    protocol_instance->parsing_frame_type = 0;
    protocol_instance->parsing_frame_seq = 0;
    protocol_instance->on_frame = RequiredParam.frame_received_handler;
    protocol_instance->tx = RequiredParam.transmit_function;
    protocol_instance->queue = (Queue_Operations){
        .instance = NULL,
        .pop = NULL,
        .push = NULL
    };
    protocol_instance->tx_seq = 0;
    protocol_instance->rx_dedup.valid = false;
    protocol_instance->ack.last_result = 0;

    UART_PROTOCOL_QUEUE_INIT(&protocol_instance->rx_queue);
    __Uart_Protocol_WriteBitFlag(protocol_instance, isCustomQueue, false);
    __Uart_Protocol_WriteBitFlag(protocol_instance, isWatingForAck, false);
    __Uart_Protocol_WriteBitFlag(protocol_instance, isInitialized, true);
    return true;
}

bool Uart_Protocol_Register_ACK(UART_protocol_t* protocol_instance, Uart_Protocol_ACKFunctionsParameters ACKParam)
{
    if (__Uart_Protocol_Check_ACKParameters(ACKParam))
    {
        protocol_instance->ack.pending_type = 0;
        protocol_instance->ack.pending_seq = 0;
        protocol_instance->ack.last_result = 0;
        protocol_instance->ack.last_tick = 0;
        protocol_instance->ack.timeout_ms = DEFAULT_TIMEOUT_THRESHOLD_MS;
        protocol_instance->ack.retry_n = 0;
        protocol_instance->ack.retry_max = DEFALUT_TIMEOUT_MAX_RETRY_TIMES;
        protocol_instance->ack.get_tick = ACKParam.GetTick;
        protocol_instance->ack.on_timeout = ACKParam.timeout_handler;
        __Uart_Protocol_WriteBitFlag(protocol_instance, isEnableAck, true);
        return true;
    }
    else
    {
        __Uart_Protocol_WriteBitFlag(protocol_instance, isEnableAck, false);
        return false;
    }
}

bool Uart_Protocol_Register_Parse_WatchDog(UART_protocol_t* protocol_instance, uint32_t (*get_tick)(void), const uint32_t time_out)
{
    if (!get_tick)
    {
        LOG_INFO("GetTick function pointer is NULL. Parse watchdog will be disabled.");
        __Uart_Protocol_WriteBitFlag(protocol_instance, isEnableParseWatchDog, false);
        return false;
    }
    if (time_out == 0u)
    {
        LOG_INFO("Time out is invaild!!! Set hardfault value: %u ms for parse watchdog.", DEFAULT_TIMEOUT_THRESHOLD_MS);
        __Uart_Protocol_WriteBitFlag(protocol_instance, isEnableParseWatchDog, false);
        return false;
    }
    protocol_instance->parse_watchdog.get_tick = get_tick;
    protocol_instance->parse_watchdog.timeout_ms = time_out;
    protocol_instance->parse_watchdog.last_tick = get_tick();
    protocol_instance->parse_watchdog.last_frame_type = (uint8_t)__Uart_Protocol_ReadCurrentState(protocol_instance);
    __Uart_Protocol_WriteBitFlag(protocol_instance, isEnableParseWatchDog, true);
    return true;
}

bool Uart_Protocol_Register_CustomQueue(UART_protocol_t* protocol_instance, Queue_Operations queue_ops)
{
    if (!queue_ops.instance || !queue_ops.push || !queue_ops.pop)
    {
        LOG_INFO("Custom queue parameters are incomplete. Custom queue will not be enabled.");
        return false;
    }
    protocol_instance->queue = queue_ops;
    __Uart_Protocol_WriteBitFlag(protocol_instance, isCustomQueue, true);
    return true;
}

bool Uart_Protocol_ProcessReceivedData8bit(UART_protocol_t* protocol_instance, uint8_t data)
{
    if (!__Uart_Protocol_IsInitialized(protocol_instance))
    {
        LOG_FATAL("Protocol instance is not initialized. Call Uart_Protocol_Init first.");
        return false;
    }
    if (!__Uart_Protocol_ReadBitFlag(protocol_instance, isCustomQueue))
    {
        return UART_PROTOCOL_QUEUE_PUSH(&protocol_instance->rx_queue, data);
    }
    return protocol_instance->queue.push(protocol_instance->queue.instance, data);
}

bool Uart_Protocol_ProcessReceivedDataBuffer(UART_protocol_t* protocol_instance, uint8_t* data, size_t len)
{
    if (!__Uart_Protocol_IsInitialized(protocol_instance))
    {
        LOG_FATAL("Protocol instance is not initialized. Call Uart_Protocol_Init first.");
        return false;
    }
    bool result = true;
    for (size_t i = 0; i < len && result; i++)
    {
        result = Uart_Protocol_ProcessReceivedData8bit(protocol_instance, data[i]);
    }
    return result;
}

/* ========================================================================
 *  Section 5 — 内部：ACK 等待 / 组帧 / 发送 / 超时重传
 * ======================================================================== */

static bool __Uart_Protocol_Backup_LastTransmitData(UART_protocol_t* protocol_instance, const uint8_t* data, size_t len)
{
    if ((data == NULL) && len > 0)
    {
        LOG_FATAL("Data pointer is NULL while length is %zu. Cannot backup data.", len);
        return false;
    }
    if (len > UART_PROTOCOL_FRAME_BUFFER_LEN)
    {
        LOG_FATAL("Data length %zu exceeds backup buffer size. Cannot backup data.", len);
        return false;
    }
    memcpy(protocol_instance->ack.backup, data, len);
    protocol_instance->ack.backup_len = len;
    return true;
}

static void __Uart_Protocol_BeginWaitingForAck(UART_protocol_t* protocol_instance)
{
    if ((protocol_instance->flags & isEnableAck) == 0)
    {
        return;
    }

    __Uart_Protocol_WriteBitFlag(protocol_instance, isWatingForAck, true);
    protocol_instance->ack.retry_n = 0;
    if (protocol_instance->ack.get_tick)
    {
        protocol_instance->ack.last_tick = protocol_instance->ack.get_tick();
    }
}

static void __Uart_Protocol_StopWaitingForAck(UART_protocol_t* protocol_instance)
{
    __Uart_Protocol_WriteBitFlag(protocol_instance, isWatingForAck, false);
    protocol_instance->ack.retry_n = 0;
    protocol_instance->ack.backup_len = 0;
    protocol_instance->ack.pending_type = 0;
    protocol_instance->ack.pending_seq = 0;
    memset(protocol_instance->ack.backup, 0, sizeof(protocol_instance->ack.backup));
}

static size_t __Uart_Protocol_Framing(Custom_Frame_HT_T HT, uint8_t* buffer, size_t buffer_size,
                                      uint8_t type, uint8_t seq, const uint8_t* data, uint8_t payload_size)
{
    if ((buffer == NULL) || (buffer_size < UART_PROTOCOL_FRAME_OVERHEAD + payload_size))
    {
        LOG_FATAL("Buffer is NULL or too small. Required size: %zu. Cannot frame data.", (size_t)(UART_PROTOCOL_FRAME_OVERHEAD + payload_size));
        return 0;
    }
    if ((data == NULL) && (payload_size > 0))
    {
        LOG_FATAL("Data pointer is NULL while payload size is %u. Cannot frame data.", payload_size);
        return 0;
    }
    buffer[0] = HT.Headerframe1;
    buffer[1] = HT.Headerframe2;
    buffer[2] = type;
    buffer[3] = seq;
    buffer[4] = payload_size;
    if (payload_size > 0)
    {
        memcpy(&buffer[UART_PROTOCOL_PAYLOAD_OFFSET], data, payload_size);
    }

    const size_t crc_offset = UART_PROTOCOL_PAYLOAD_OFFSET + payload_size;
    const uint32_t crc = crc32_calc(buffer, crc_offset);
    wr_u32_be(&buffer[crc_offset], crc);

    buffer[crc_offset + 4u] = HT.Tailframe1;
    buffer[crc_offset + 5u] = HT.Tailframe2;
    return UART_PROTOCOL_FRAME_OVERHEAD + payload_size;
}

static bool __Uart_Protocol_TransmitRawData(UART_protocol_t* protocol_instance, const uint8_t* data, uint16_t len)
{
    if (!__Uart_Protocol_IsInitialized(protocol_instance))
    {
        LOG_FATAL("Protocol instance is not initialized. Call Uart_Protocol_Init first.");
        return false;
    }
    if ((data == NULL) && (len > 0))
    {
        LOG_FATAL("Data pointer is NULL while length is %u. Cannot transmit data.", len);
        return false;
    }
    if (!protocol_instance->tx)
    {
        LOG_FATAL("Transmit function pointer is NULL. Cannot transmit data.");
        return false;
    }
    return protocol_instance->tx(data, len);
}

static bool Uart_Protocol_TransmitAck(UART_protocol_t* protocol_instance, uint8_t acked_cmd, uint8_t seq, uint8_t result)
{
    uint8_t frame[UART_PROTOCOL_FRAME_BUFFER_LEN];
    uint8_t payload[2] = {acked_cmd, result};
    const size_t frame_len = __Uart_Protocol_Framing(protocol_instance->frame_cfg, frame, sizeof(frame),
                                                     UART_PROTOCOL_ACK_TYPE, seq, payload, 2u);
    if (frame_len == 0)
    {
        return false;
    }
    return __Uart_Protocol_TransmitRawData(protocol_instance, frame, (uint16_t)frame_len);
}

static bool Uart_Protocol_TransmitData(UART_protocol_t* protocol_instance, const uint8_t* data,
                                       uint8_t type, uint8_t len, uint8_t seq)
{
    if (!__Uart_Protocol_IsInitialized(protocol_instance))
    {
        LOG_FATAL("Protocol instance is not initialized. Call Uart_Protocol_Init first.");
        return false;
    }
    if ((data == NULL) && (len > 0))
    {
        LOG_FATAL("Data pointer is NULL while payload length is %u. Cannot transmit data.", len);
        return false;
    }
    if (!protocol_instance->tx)
    {
        LOG_FATAL("Transmit function pointer is NULL. Cannot transmit data.");
        return false;
    }
    if (len > UART_PROTOCOL_MAX_PAYLOAD_SIZE)
    {
        LOG_WARN("Data length %u exceeds maximum payload size. Cannot transmit data.", len);
        return false;
    }

    uint8_t frame[UART_PROTOCOL_FRAME_BUFFER_LEN];
    const size_t frame_len = __Uart_Protocol_Framing(protocol_instance->frame_cfg, frame, sizeof(frame),
                                                     type, seq, data, len);
    if (frame_len == 0)
    {
        LOG_FATAL("Failed to frame data for transmission. Type: 0x%02X, Length: %u.", type, len);
        if (type != UART_PROTOCOL_ACK_TYPE)
        {
            __Uart_Protocol_StopWaitingForAck(protocol_instance);
        }
        return false;
    }

    if (!__Uart_Protocol_TransmitRawData(protocol_instance, frame, (uint16_t)frame_len))
    {
        LOG_FATAL("Failed to transmit frame. Type: 0x%02X, Length: %u.", type, len);
        if (type != UART_PROTOCOL_ACK_TYPE)
        {
            __Uart_Protocol_StopWaitingForAck(protocol_instance);
        }
        return false;
    }

    if (type != UART_PROTOCOL_ACK_TYPE)
    {
        if (!__Uart_Protocol_Backup_LastTransmitData(protocol_instance, frame, frame_len))
        {
            __Uart_Protocol_StopWaitingForAck(protocol_instance);
            return false;
        }
        protocol_instance->ack.pending_type = type;
        protocol_instance->ack.pending_seq = seq;
        __Uart_Protocol_BeginWaitingForAck(protocol_instance);
    }

    return true;
}

static bool __Uart_Protocol_Retry(UART_protocol_t* protocol_instance)
{
    if (protocol_instance->ack.retry_n < protocol_instance->ack.retry_max)
    {
        protocol_instance->ack.retry_n++;
        return __Uart_Protocol_TransmitRawData(protocol_instance, protocol_instance->ack.backup,
                                               (uint16_t)protocol_instance->ack.backup_len);
    }
    else
    {
        const uint8_t pending_frame_type = protocol_instance->ack.pending_type;
        const uint8_t pending_frame_seq = protocol_instance->ack.pending_seq;
        __Uart_Protocol_StopWaitingForAck(protocol_instance);
        LOG_WARN("Exceeded maximum retry attempts for ACK. Exiting waiting for ACK state.");
        if (protocol_instance->ack.on_timeout)
        {
            protocol_instance->ack.on_timeout(pending_frame_type, pending_frame_seq);
        }
        return false;
    }
}

static void __Uart_Protocol_parseWatchDog(UART_protocol_t* protocol_instance)
{
    if (!__Uart_Protocol_ReadBitFlag(protocol_instance, isEnableParseWatchDog))
    {
        return;
    }
    Frame_Process_Type current_state = __Uart_Protocol_ReadCurrentState(protocol_instance);
    if (current_state == UART_protocol_WaitingHeader1)
    {
        protocol_instance->parse_watchdog.last_tick = protocol_instance->parse_watchdog.get_tick();
        return;
    }
    else if (current_state != (Frame_Process_Type)protocol_instance->parse_watchdog.last_frame_type)
    {
        protocol_instance->parse_watchdog.last_frame_type = (uint8_t)current_state;
        protocol_instance->parse_watchdog.last_tick = protocol_instance->parse_watchdog.get_tick();
        return;
    }
    else
    {
        uint32_t current_tick = protocol_instance->parse_watchdog.get_tick();
        uint32_t elapsed = current_tick - protocol_instance->parse_watchdog.last_tick;
        if (elapsed > protocol_instance->parse_watchdog.timeout_ms)
        {
            LOG_DEBUG("Parse stage %d exceeded timeout threshold. Resetting to wait for Headerframe1.", current_state);
            __Uart_Protocol_ResetReceiveState(protocol_instance);
            protocol_instance->parse_watchdog.last_tick = current_tick;
        }
    }
}

static bool __Uart_Protocol_ElapsedTimeExceeded(UART_protocol_t* protocol_instance)
{
    if ((protocol_instance->flags & isEnableAck) == 0 || (protocol_instance->flags & isWatingForAck) == 0)
    {
        return false;
    }
    if (!protocol_instance->ack.get_tick)
    {
        LOG_FATAL("GetTick function pointer is NULL. Cannot check elapsed time.");
        return false;
    }
    uint32_t current_tick = protocol_instance->ack.get_tick();
    uint32_t elapsed = current_tick - protocol_instance->ack.last_tick;
    if (elapsed > protocol_instance->ack.timeout_ms)
    {
        protocol_instance->ack.last_tick = current_tick;
        LOG_DEBUG("Elapsed time %u ms exceeded threshold. Attempting to retry transmission. Try times: %zu.", elapsed, protocol_instance->ack.retry_n);
        return __Uart_Protocol_Retry(protocol_instance);
    }
    return false;
}

/* ========================================================================
 *  Section 6 — 公开 API（发送帧 & 主循环）
 * ======================================================================== */

static bool __Uart_Protocol_ValidateTransmit(UART_protocol_t* protocol_instance, const uint8_t* data, uint8_t type, uint8_t len)
{
    if (!__Uart_Protocol_IsInitialized(protocol_instance))
    {
        LOG_FATAL("Protocol instance is not initialized. Call Uart_Protocol_Init first.");
        return false;
    }
    if (type == UART_PROTOCOL_ACK_TYPE)
    {
        LOG_WARN("Frame type 0x%02X is reserved for ACK frames. Consider using a different type for data frames.", UART_PROTOCOL_ACK_TYPE);
        return false;
    }
    if ((data == NULL) && (len > 0))
    {
        LOG_FATAL("Data pointer is NULL while payload length is %u. Cannot transmit data.", len);
        return false;
    }
    if (!protocol_instance->tx)
    {
        LOG_FATAL("Transmit function pointer is NULL. Cannot transmit data.");
        return false;
    }
    if (len > UART_PROTOCOL_MAX_PAYLOAD_SIZE)
    {
        LOG_WARN("Data length %u exceeds maximum payload size. Cannot transmit data.", len);
        return false;
    }
    if (__Uart_Protocol_ReadBitFlag(protocol_instance, isEnableAck) &&
        __Uart_Protocol_ReadBitFlag(protocol_instance, isWatingForAck))
    {
        LOG_WARN("Stop-and-wait: previous frame is still waiting for ACK. Cannot transmit another frame.");
        return false;
    }
    return true;
}

bool Uart_Protocol_Transmit_Frame(UART_protocol_t* protocol_instance, const uint8_t* data, uint8_t type, uint8_t len)
{
    if (!__Uart_Protocol_ValidateTransmit(protocol_instance, data, type, len))
    {
        return false;
    }
    const uint8_t seq = protocol_instance->tx_seq;
    if (!Uart_Protocol_TransmitData(protocol_instance, data, type, len, seq))
    {
        return false;
    }
    protocol_instance->tx_seq = (uint8_t)(seq + 1u);
    return true;
}

bool Uart_Protocol_Transmit_Frame_Seq(UART_protocol_t* protocol_instance, const uint8_t* data, uint8_t type, uint8_t len, uint8_t seq)
{
    if (!__Uart_Protocol_ValidateTransmit(protocol_instance, data, type, len))
    {
        return false;
    }
    if (!Uart_Protocol_TransmitData(protocol_instance, data, type, len, seq))
    {
        return false;
    }
    protocol_instance->tx_seq = (uint8_t)(seq + 1u);
    return true;
}

bool Uart_Protocol_Loop(UART_protocol_t* protocol_instance)
{
    if (!__Uart_Protocol_IsInitialized(protocol_instance))
    {
        LOG_FATAL("Protocol instance is not initialized. Call Uart_Protocol_Init first.");
        return false;
    }
    __Uart_Protocol_parseWatchDog(protocol_instance);
    (void)__Uart_Protocol_ElapsedTimeExceeded(protocol_instance);
    return Uart_Protocol_Analysis(protocol_instance);
}
