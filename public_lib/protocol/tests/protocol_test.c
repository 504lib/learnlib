#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "protocol.h"
#include "crc32.h"

#define TEST_HEADER1 0xAAu
#define TEST_HEADER2 0x55u
#define TEST_TAIL1   0x0Du
#define TEST_TAIL2   0x0Au
#define TEST_ACK_TYPE 0xFFu
#define TEST_FRAME_OVERHEAD 11u
#define TEST_MAX_PAYLOAD (UART_PROTOCOL_FRAME_BUFFER_LEN - TEST_FRAME_OVERHEAD)
#define TEST_MAX_FRAME_LEN UART_PROTOCOL_FRAME_BUFFER_LEN

DECLARE_STATIC_QUEUE(TestByteQueue, uint8_t, 64)

typedef struct
{
    uint8_t buffer[UART_PROTOCOL_FRAME_BUFFER_LEN * 8u];
    size_t len;
    size_t call_count;
} transmit_spy_t;

typedef struct
{
    uint8_t frame_type;
    uint8_t frame_seq;
    uint8_t payload[UART_PROTOCOL_FRAME_BUFFER_LEN];
    uint16_t len;
    size_t call_count;
} receive_spy_t;

typedef struct
{
    uint8_t frame_type;
    uint8_t frame_seq;
    size_t call_count;
} timeout_spy_t;

typedef struct
{
    UART_protocol_t protocol;
    TestByteQueue_t queue;
    transmit_spy_t tx_spy;
    receive_spy_t rx_spy;
    timeout_spy_t timeout_spy;
} protocol_fixture_t;

static protocol_fixture_t* g_active_fixture = NULL;
static uint32_t g_fake_tick = 0;

static bool queue_push(void* queue_instance, const uint8_t data)
{
    return TestByteQueue_PUSH((TestByteQueue_t*)queue_instance, data);
}

static bool queue_pop(void* queue_instance, uint8_t* data)
{
    return TestByteQueue_POP((TestByteQueue_t*)queue_instance, data);
}

static size_t build_frame(uint8_t* output, uint8_t type, uint8_t seq,
                          const uint8_t* payload, uint8_t len)
{
    output[0] = TEST_HEADER1;
    output[1] = TEST_HEADER2;
    output[2] = type;
    output[3] = seq;
    output[4] = len;
    if (len > 0u)
    {
        memcpy(&output[5], payload, len);
    }
    const uint32_t crc = crc32_calc(output, 5u + len);
    wr_u32_be(&output[5u + len], crc);
    output[9u + len] = TEST_TAIL1;
    output[10u + len] = TEST_TAIL2;
    return (size_t)(TEST_FRAME_OVERHEAD + len);
}

static bool test_transmit(const uint8_t* data, uint16_t len)
{
    assert(g_active_fixture != NULL);
    assert(data != NULL || len == 0u);
    assert(g_active_fixture->tx_spy.len + len <= sizeof(g_active_fixture->tx_spy.buffer));

    memcpy(&g_active_fixture->tx_spy.buffer[g_active_fixture->tx_spy.len], data, len);
    g_active_fixture->tx_spy.len += len;
    g_active_fixture->tx_spy.call_count += 1u;
    return true;
}

static void test_receive_handler(uint8_t frame_type, uint8_t frame_seq,
                                 const uint8_t* frame_data, uint16_t frame_len)
{
    assert(g_active_fixture != NULL);
    g_active_fixture->rx_spy.frame_type = frame_type;
    g_active_fixture->rx_spy.frame_seq = frame_seq;
    g_active_fixture->rx_spy.len = frame_len;
    g_active_fixture->rx_spy.call_count += 1u;
    if (frame_len > 0u)
    {
        memcpy(g_active_fixture->rx_spy.payload, frame_data, frame_len);
    }
}

static void test_timeout_handler(uint8_t current_frame_type, uint8_t current_frame_seq)
{
    assert(g_active_fixture != NULL);
    g_active_fixture->timeout_spy.frame_type = current_frame_type;
    g_active_fixture->timeout_spy.frame_seq = current_frame_seq;
    g_active_fixture->timeout_spy.call_count += 1u;
}

static uint32_t test_get_tick(void)
{
    return g_fake_tick;
}

static void reset_fixture(protocol_fixture_t* fixture, bool enable_ack)
{
    Uart_Protocol_FunctionsParameters required = {
        .Head_Tial_Frame_struct = {
            .Headerframe1 = TEST_HEADER1,
            .Headerframe2 = TEST_HEADER2,
            .Tailframe1 = TEST_TAIL1,
            .Tailframe2 = TEST_TAIL2,
        },
        .transmit_function = test_transmit,
        .frame_received_handler = test_receive_handler,
    };

    memset(fixture, 0, sizeof(*fixture));
    TestByteQueue_INIT(&fixture->queue);
    g_active_fixture = fixture;
    g_fake_tick = 0u;

    assert(Uart_Protocol_Init(&fixture->protocol, required));
    assert(Uart_Protocol_Register_CustomQueue(&fixture->protocol, (Queue_Operations){
        .instance = &fixture->queue,
        .push = queue_push,
        .pop = queue_pop,
    }));

    if (enable_ack)
    {
        Uart_Protocol_ACKFunctionsParameters ack_param = {
            .timeout_handler = test_timeout_handler,
            .GetTick = test_get_tick,
        };
        assert(Uart_Protocol_Register_ACK(&fixture->protocol, ack_param));
    }
}

static void feed_frame(protocol_fixture_t* fixture, const uint8_t* frame, size_t len)
{
    assert(Uart_Protocol_ProcessReceivedDataBuffer(&fixture->protocol, (uint8_t*)frame, len));
    for (size_t index = 0; index < len; ++index)
    {
        (void)Uart_Protocol_Loop(&fixture->protocol);
    }
}

static bool protocol_is_waiting_ack(const protocol_fixture_t* fixture)
{
    return (fixture->protocol.flags & (uint32_t)(1u << 2)) != 0u;
}

static void test_crc32_vectors(void)
{
    const uint8_t text[] = "123456789";

    assert(crc32_calc(NULL, 0u) == 0x00000000u);
    assert(crc32_calc(text, 0u) == 0x00000000u);
    assert(crc32_calc(text, sizeof(text) - 1u) == 0xCBF43926u);

    uint32_t crc = crc32_begin();
    crc = crc32_update(crc, text, 4u);
    crc = crc32_update(crc, &text[4], 5u);
    assert(crc32_final(crc) == 0xCBF43926u);
}

static void test_receive_zero_length_frame_without_ack(void)
{
    protocol_fixture_t fixture;
    uint8_t frame[TEST_MAX_FRAME_LEN];
    const size_t frame_len = build_frame(frame, 0x10u, 0x42u, NULL, 0u);

    reset_fixture(&fixture, false);
    feed_frame(&fixture, frame, frame_len);

    assert(fixture.rx_spy.call_count == 1u);
    assert(fixture.rx_spy.frame_type == 0x10u);
    assert(fixture.rx_spy.frame_seq == 0x42u);
    assert(fixture.rx_spy.len == 0u);
    assert(fixture.tx_spy.call_count == 0u);
}

static void test_receive_frame_with_bad_crc_is_ignored(void)
{
    protocol_fixture_t fixture;
    uint8_t frame[TEST_MAX_FRAME_LEN];
    const uint8_t payload[] = {0x01u, 0x02u, 0x03u};
    const size_t frame_len = build_frame(frame, 0x22u, 0x07u, payload, (uint8_t)sizeof(payload));

    reset_fixture(&fixture, false);
    frame[5u + sizeof(payload)] ^= 0x01u;
    feed_frame(&fixture, frame, frame_len);

    assert(fixture.rx_spy.call_count == 0u);
    assert(fixture.tx_spy.call_count == 0u);
}

static void test_receive_oversized_length_recovers_on_next_valid_frame(void)
{
    protocol_fixture_t fixture;
    uint8_t invalid_frame[] = {
        TEST_HEADER1, TEST_HEADER2, 0x33u, 0x01u, (uint8_t)(TEST_MAX_PAYLOAD + 1u),
        0x00u, 0x00u, 0x00u, 0x00u, TEST_TAIL1, TEST_TAIL2,
    };
    uint8_t valid_frame[TEST_MAX_FRAME_LEN];
    const uint8_t payload[] = {0xABu};
    const size_t valid_len = build_frame(valid_frame, 0x44u, 0x09u, payload, (uint8_t)sizeof(payload));

    reset_fixture(&fixture, false);
    feed_frame(&fixture, invalid_frame, sizeof(invalid_frame));
    feed_frame(&fixture, valid_frame, valid_len);

    assert(fixture.rx_spy.call_count == 1u);
    assert(fixture.rx_spy.frame_type == 0x44u);
    assert(fixture.rx_spy.frame_seq == 0x09u);
    assert(fixture.rx_spy.len == sizeof(payload));
    assert(fixture.rx_spy.payload[0] == 0xABu);
}

static void test_transmit_rejects_payload_over_max_length(void)
{
    protocol_fixture_t fixture;
    uint8_t payload[TEST_MAX_PAYLOAD + 1u];

    memset(payload, 0x5Au, sizeof(payload));
    reset_fixture(&fixture, false);

    assert(!Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x55u, (uint8_t)sizeof(payload)));
    assert(fixture.tx_spy.call_count == 0u);
}

static void test_transmit_max_payload_and_auto_seq(void)
{
    protocol_fixture_t fixture;
    uint8_t payload[TEST_MAX_PAYLOAD];
    uint8_t expected_frame[TEST_MAX_FRAME_LEN];
    size_t expected_len;

    for (size_t index = 0; index < sizeof(payload); ++index)
    {
        payload[index] = (uint8_t)(0x10u + index);
    }
    expected_len = build_frame(expected_frame, 0x66u, 0x00u, payload, (uint8_t)sizeof(payload));

    reset_fixture(&fixture, false);

    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x66u, (uint8_t)sizeof(payload)));
    assert(fixture.tx_spy.call_count == 1u);
    assert(fixture.tx_spy.len == expected_len);
    assert(memcmp(fixture.tx_spy.buffer, expected_frame, expected_len) == 0);

    const uint8_t second_payload[] = {0x01u};
    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, second_payload, 0x67u, 1u));
    assert(fixture.tx_spy.call_count == 2u);
    const size_t second_offset = expected_len;
    const size_t second_len = TEST_FRAME_OVERHEAD + 1u;
    assert(fixture.tx_spy.len == expected_len + second_len);
    assert(fixture.tx_spy.buffer[second_offset + 3u] == 0x01u);
    assert(fixture.tx_spy.buffer[second_offset + 4u] == 1u);
    assert(fixture.tx_spy.buffer[second_offset + 5u] == 0x01u);
}

static void test_transmit_explicit_seq_and_wrap(void)
{
    protocol_fixture_t fixture;
    const uint8_t payload[] = {0x12u, 0x34u};
    uint8_t expected[TEST_MAX_FRAME_LEN];

    reset_fixture(&fixture, false);
    build_frame(expected, 0x70u, 0xFEu, payload, (uint8_t)sizeof(payload));

    assert(Uart_Protocol_Transmit_Frame_Seq(&fixture.protocol, payload, 0x70u, (uint8_t)sizeof(payload), 0xFEu));
    assert(fixture.tx_spy.buffer[3] == 0xFEu);
    assert(memcmp(fixture.tx_spy.buffer, expected, TEST_FRAME_OVERHEAD + sizeof(payload)) == 0);

    /* 下一次自动发送应使用 seq + 1 = 0xFF，再下一次回绕到 0x00 */
    const uint8_t next_payload[] = {0x55u};
    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, next_payload, 0x71u, 1u));
    const size_t second_offset = TEST_FRAME_OVERHEAD + sizeof(payload);
    assert(fixture.tx_spy.buffer[second_offset + 3u] == 0xFFu);

    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, next_payload, 0x72u, 1u));
    const size_t third_offset = second_offset + TEST_FRAME_OVERHEAD + 1u;
    assert(fixture.tx_spy.buffer[third_offset + 3u] == 0x00u);
}

static void test_ack_enabled_receive_sends_ack_with_seq(void)
{
    protocol_fixture_t fixture;
    uint8_t frame[TEST_MAX_FRAME_LEN];
    uint8_t ack_frame[TEST_MAX_FRAME_LEN];
    const uint8_t payload[] = {0xC1u, 0xC2u};
    const uint8_t ack_payload[] = {0x77u, 0x00u};
    const size_t frame_len = build_frame(frame, 0x77u, 0x99u, payload, (uint8_t)sizeof(payload));
    const size_t ack_len = build_frame(ack_frame, TEST_ACK_TYPE, 0x99u, ack_payload, 2u);

    reset_fixture(&fixture, true);
    feed_frame(&fixture, frame, frame_len);

    assert(fixture.rx_spy.call_count == 1u);
    assert(fixture.rx_spy.frame_seq == 0x99u);
    assert(fixture.tx_spy.call_count == 1u);
    assert(fixture.tx_spy.len == ack_len);
    assert(memcmp(fixture.tx_spy.buffer, ack_frame, ack_len) == 0);
}

static void test_ack_timeout_retries_same_frame_then_completes(void)
{
    protocol_fixture_t fixture;
    uint8_t payload[] = {0x12u, 0x34u};
    uint8_t expected_frame[TEST_MAX_FRAME_LEN];
    uint8_t ack_frame[TEST_MAX_FRAME_LEN];
    const uint8_t ack_payload[] = {0x88u, 0x00u};
    const size_t expected_len = build_frame(expected_frame, 0x88u, 0x00u, payload, (uint8_t)sizeof(payload));
    const size_t ack_len = build_frame(ack_frame, TEST_ACK_TYPE, 0x00u, ack_payload, 2u);

    reset_fixture(&fixture, true);
    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x88u, (uint8_t)sizeof(payload)));
    assert(fixture.tx_spy.call_count == 1u);
    assert(fixture.tx_spy.len == expected_len);
    assert(memcmp(fixture.tx_spy.buffer, expected_frame, expected_len) == 0);

    g_fake_tick = fixture.protocol.ack.timeout_ms + 1u;
    assert(Uart_Protocol_Loop(&fixture.protocol));
    assert(fixture.tx_spy.call_count == 2u);
    assert(fixture.tx_spy.len == expected_len * 2u);
    assert(memcmp(&fixture.tx_spy.buffer[expected_len], expected_frame, expected_len) == 0);

    feed_frame(&fixture, ack_frame, ack_len);
    assert(!protocol_is_waiting_ack(&fixture));
    const size_t len_after_ack = fixture.tx_spy.len;

    g_fake_tick += fixture.protocol.ack.timeout_ms + 1u;
    assert(Uart_Protocol_Loop(&fixture.protocol));
    assert(fixture.tx_spy.len == len_after_ack);
    assert(fixture.timeout_spy.call_count == 0u);
    assert(fixture.protocol.ack.last_result == 0u);
}

static void test_ack_timeout_hits_max_retry_and_calls_timeout_handler(void)
{
    protocol_fixture_t fixture;
    uint8_t payload[] = {0x99u};

    reset_fixture(&fixture, true);
    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x99u, (uint8_t)sizeof(payload)));

    for (size_t retry = 0; retry < fixture.protocol.ack.retry_max; ++retry)
    {
        g_fake_tick += fixture.protocol.ack.timeout_ms + 1u;
        assert(Uart_Protocol_Loop(&fixture.protocol));
    }

    g_fake_tick += fixture.protocol.ack.timeout_ms + 1u;
    assert(Uart_Protocol_Loop(&fixture.protocol));
    assert(fixture.timeout_spy.call_count == 1u);
    assert(fixture.timeout_spy.frame_type == 0x99u);
    assert(fixture.timeout_spy.frame_seq == 0x00u);
}

static void test_duplicate_frame_is_reacked_without_callback(void)
{
    protocol_fixture_t fixture;
    uint8_t frame[TEST_MAX_FRAME_LEN];
    uint8_t expected_ack[TEST_MAX_FRAME_LEN];
    const uint8_t payload[] = {0x01u, 0x02u};
    const uint8_t ack_payload[] = {0x55u, 0x00u};
    const size_t frame_len = build_frame(frame, 0x55u, 0x21u, payload, (uint8_t)sizeof(payload));
    const size_t ack_len = build_frame(expected_ack, TEST_ACK_TYPE, 0x21u, ack_payload, 2u);

    reset_fixture(&fixture, true);
    feed_frame(&fixture, frame, frame_len);
    feed_frame(&fixture, frame, frame_len);

    assert(fixture.rx_spy.call_count == 1u);
    assert(fixture.tx_spy.call_count == 2u);
    assert(fixture.tx_spy.len == ack_len * 2u);
    assert(memcmp(&fixture.tx_spy.buffer[0], expected_ack, ack_len) == 0);
    assert(memcmp(&fixture.tx_spy.buffer[ack_len], expected_ack, ack_len) == 0);
}

static void test_stale_ack_is_ignored(void)
{
    protocol_fixture_t fixture;
    uint8_t payload[] = {0x01u};
    uint8_t ack_wrong_seq[TEST_MAX_FRAME_LEN];
    uint8_t ack_wrong_cmd[TEST_MAX_FRAME_LEN];
    uint8_t ack_ok[TEST_MAX_FRAME_LEN];
    const uint8_t ack_payload_ok[] = {0x88u, 0x00u};
    const uint8_t ack_payload_wrong_cmd[] = {0x89u, 0x00u};
    const size_t ack_ok_len = build_frame(ack_ok, TEST_ACK_TYPE, 0x00u, ack_payload_ok, 2u);
    const size_t ack_wrong_seq_len = build_frame(ack_wrong_seq, TEST_ACK_TYPE, 0x01u, ack_payload_ok, 2u);
    const size_t ack_wrong_cmd_len = build_frame(ack_wrong_cmd, TEST_ACK_TYPE, 0x00u, ack_payload_wrong_cmd, 2u);

    reset_fixture(&fixture, true);
    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x88u, (uint8_t)sizeof(payload)));
    assert(protocol_is_waiting_ack(&fixture));

    feed_frame(&fixture, ack_wrong_seq, ack_wrong_seq_len);
    assert(protocol_is_waiting_ack(&fixture));

    feed_frame(&fixture, ack_wrong_cmd, ack_wrong_cmd_len);
    assert(protocol_is_waiting_ack(&fixture));

    feed_frame(&fixture, ack_ok, ack_ok_len);
    assert(!protocol_is_waiting_ack(&fixture));

    const size_t tx_len_after_ack = fixture.tx_spy.len;
    g_fake_tick += fixture.protocol.ack.timeout_ms + 1u;
    assert(Uart_Protocol_Loop(&fixture.protocol));
    assert(fixture.tx_spy.len == tx_len_after_ack);
    assert(fixture.timeout_spy.call_count == 0u);
}

static void test_parse_watchdog_resets_partial_frame(void)
{
    protocol_fixture_t fixture;
    const uint8_t header[2] = {TEST_HEADER1, TEST_HEADER2};
    uint8_t valid_frame[TEST_MAX_FRAME_LEN];
    const uint8_t payload[] = {0xABu};
    const size_t valid_len = build_frame(valid_frame, 0x44u, 0x05u, payload, (uint8_t)sizeof(payload));

    reset_fixture(&fixture, false);
    assert(Uart_Protocol_Register_Parse_WatchDog(&fixture.protocol, test_get_tick, 200u));

    assert(Uart_Protocol_ProcessReceivedDataBuffer(&fixture.protocol, (uint8_t*)header, sizeof(header)));
    assert(Uart_Protocol_Loop(&fixture.protocol)); /* H1 -> WaitingHeader2 */
    assert(Uart_Protocol_Loop(&fixture.protocol)); /* H2 -> WaitingType */

    g_fake_tick += 201u;
    assert(Uart_Protocol_Loop(&fixture.protocol)); /* synchronize watchdog to WaitingType */
    assert(Uart_Protocol_Loop(&fixture.protocol)); /* state unchanged, no reset yet */
    assert(fixture.protocol.parse_state != 0u);

    g_fake_tick += 201u;
    assert(Uart_Protocol_Loop(&fixture.protocol));
    assert(fixture.protocol.parse_state == 0u);

    feed_frame(&fixture, valid_frame, valid_len);
    assert(fixture.rx_spy.call_count == 1u);
    assert(fixture.rx_spy.frame_type == 0x44u);
    assert(fixture.rx_spy.frame_seq == 0x05u);
    assert(fixture.rx_spy.len == sizeof(payload));
}

static void test_receive_with_noise_and_fragmentation(void)
{
    protocol_fixture_t fixture;
    uint8_t frame[TEST_MAX_FRAME_LEN];
    uint8_t stream[64];
    const uint8_t payload[] = {0xDEu, 0xADu, 0xBEu, 0xEFu};
    const size_t frame_len = build_frame(frame, 0x45u, 0xFEu, payload, (uint8_t)sizeof(payload));

    reset_fixture(&fixture, false);
    stream[0] = 0x00u;
    stream[1] = 0xAAu; /* dangling header byte followed by non-header */

    memcpy(&stream[2], frame, frame_len);
    const size_t stream_len = 2u + frame_len;

    for (size_t i = 0; i < stream_len; ++i)
    {
        assert(Uart_Protocol_ProcessReceivedData8bit(&fixture.protocol, stream[i]));
        assert(Uart_Protocol_Loop(&fixture.protocol));
    }

    assert(fixture.rx_spy.call_count == 1u);
    assert(fixture.rx_spy.frame_type == 0x45u);
    assert(fixture.rx_spy.frame_seq == 0xFEu);
    assert(fixture.rx_spy.len == sizeof(payload));
    assert(memcmp(fixture.rx_spy.payload, payload, sizeof(payload)) == 0);
}

static void test_stop_and_wait_rejects_second_frame_while_waiting(void)
{
    protocol_fixture_t fixture;
    const uint8_t payload[] = {0x01u};
    uint8_t ack_frame[TEST_MAX_FRAME_LEN];
    const uint8_t ack_payload[] = {0x90u, 0x00u};
    const size_t ack_len = build_frame(ack_frame, TEST_ACK_TYPE, 0x00u, ack_payload, 2u);

    reset_fixture(&fixture, true);
    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x90u, 1u));
    assert(protocol_is_waiting_ack(&fixture));
    assert(fixture.tx_spy.call_count == 1u);

    /* 前一行仍等待 ACK，stop-and-wait 必须拒绝新的数据帧且不覆盖待确认帧 */
    assert(!Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x91u, 1u));
    assert(fixture.tx_spy.call_count == 1u);
    assert(protocol_is_waiting_ack(&fixture));

    feed_frame(&fixture, ack_frame, ack_len);
    assert(!protocol_is_waiting_ack(&fixture));

    assert(Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, 0x91u, 1u));
    assert(fixture.tx_spy.call_count == 2u);
    const size_t second_offset = TEST_FRAME_OVERHEAD + 1u;
    assert(fixture.tx_spy.buffer[second_offset + 3u] == 0x01u);
}

static void test_ack_type_cannot_be_used_for_data_frames(void)
{
    protocol_fixture_t fixture;
    const uint8_t payload[] = {0x01u};

    reset_fixture(&fixture, false);
    assert(!Uart_Protocol_Transmit_Frame(&fixture.protocol, payload, TEST_ACK_TYPE, 1u));
    assert(fixture.tx_spy.call_count == 0u);
}

int main(void)
{
    test_crc32_vectors();
    test_receive_zero_length_frame_without_ack();
    test_receive_frame_with_bad_crc_is_ignored();
    test_receive_oversized_length_recovers_on_next_valid_frame();
    test_transmit_rejects_payload_over_max_length();
    test_transmit_max_payload_and_auto_seq();
    test_transmit_explicit_seq_and_wrap();
    test_ack_enabled_receive_sends_ack_with_seq();
    test_ack_timeout_retries_same_frame_then_completes();
    test_ack_timeout_hits_max_retry_and_calls_timeout_handler();
    test_duplicate_frame_is_reacked_without_callback();
    test_stale_ack_is_ignored();
    test_parse_watchdog_resets_partial_frame();
    test_receive_with_noise_and_fragmentation();
    test_stop_and_wait_rejects_second_frame_while_waiting();
    test_ack_type_cannot_be_used_for_data_frames();

    puts("protocol_test: all tests passed");
    return 0;
}
