#include "ssm.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #condition); \
        return false; \
    } \
} while (0)

#define SHARD_CAPACITY (SSM_MAX_SHARDS * SSM_SHARD_BYTES)

static uint8_t input[SSM_MAX_AU_BYTES + 1];
static uint8_t output[SSM_MAX_AU_BYTES];
static uint8_t wire[SHARD_CAPACITY];

static const uint8_t key_prefix[] = {
    0, 0, 0, 1, 0x46, 1, 0x50,         /* AUD */
    0, 0, 1, 0x40, 1, 0x99,            /* VPS */
    0, 0, 0, 1, 0x42, 1, 0x99,         /* SPS */
    0, 0, 1, 0x44, 1, 0x99,            /* PPS */
    0, 0, 0, 1, 0x4e, 1, 0x99,         /* Prefix SEI */
    0, 0, 1, 0x26, 1, 0xaa,            /* First IDR slice */
};
static const uint8_t p_prefix[] = {0, 0, 1, 2, 1, 0x90};
static const uint8_t more_key[] = {0, 0, 0, 1, 0x26, 1, 0x55};
static const uint8_t suffix[] = {0, 0, 1, 0x50, 1, 0x99, 0, 0};

static void make_au(uint32_t bytes, uint32_t idr) {
    memset(input, 0xa5, bytes);
    if (idr) {
        memcpy(input, key_prefix, sizeof(key_prefix));
        if (bytes > 1010) {
            /* Cross a shard boundary in the middle of the start code. */
            memcpy(input + 966, more_key, sizeof(more_key));
        }
        memcpy(input + bytes - sizeof(suffix), suffix, sizeof(suffix));
    } else {
        memcpy(input, p_prefix, sizeof(p_prefix));
    }
}

static const uint8_t *shard_at(uint32_t i) {
    return wire + i * SSM_SHARD_BYTES;
}

static uint32_t data_shards_at(uint32_t i) {
    const uint8_t *shard = shard_at(i);
    return ((uint32_t)shard[31] << 2) | (shard[30] >> 6);
}

static bool feed(uint32_t i) {
    const int32_t result = ssm_rx_feed(shard_at(i), SSM_SHARD_BYTES);
    return result == SSM_OK || result == SSM_READY;
}

static bool packetize(uint32_t bytes, uint32_t idr, uint64_t pts,
                      uint32_t frame, uint32_t sequence, uint32_t *count) {
    make_au(bytes, idr);
    return ssm_packetize(input, bytes, idr, pts, frame, sequence, wire,
                         sizeof(wire), count) == SSM_OK;
}

static bool expect_au(uint32_t size, uint32_t expected_idr, uint64_t expected_pts,
                       uint32_t expected_frame) {
    uint32_t bytes = UINT32_MAX, idr = UINT32_MAX, frame = UINT32_MAX;
    uint64_t pts = UINT64_MAX;
    CHECK(ssm_rx_poll(output, (uint32_t)sizeof(output), &bytes, &idr, &frame, &pts) == SSM_READY);
    CHECK(bytes == size);
    CHECK(idr == expected_idr && pts == expected_pts && frame == expected_frame);
    CHECK(memcmp(input, output, size) == 0);
    return true;
}

static bool expect_empty(void) {
    uint32_t bytes = UINT32_MAX, idr = UINT32_MAX, frame = UINT32_MAX;
    uint64_t pts = UINT64_MAX;
    CHECK(ssm_rx_poll(NULL, 0, &bytes, &idr, &frame, &pts) == SSM_OK);
    CHECK(bytes == 0 && idr == UINT32_MAX && frame == UINT32_MAX && pts == UINT64_MAX);
    return true;
}

static bool test_lifecycle_and_capacity(void) {
    uint32_t count = 0;
    CHECK(ssm_version() == SSM_ABI_VERSION);
    CHECK(ssm_rx_close() == SSM_ERR_STATE);
    CHECK(ssm_rx_feed(wire, SSM_SHARD_BYTES) == SSM_ERR_STATE);
    CHECK(ssm_rx_open(9) == SSM_ERR_CONFIG);
    CHECK(ssm_rx_open(8) == SSM_OK);
    CHECK(ssm_rx_open(10) == SSM_ERR_STATE);
    CHECK(expect_empty());

    memset(wire, 0x17, sizeof(wire));
    make_au(72, 1);
    CHECK(ssm_packetize(input, 72, 1, 0, 1, 0, wire, 2015, &count) == SSM_ERR_CAPACITY);
    CHECK(count == 0 && wire[0] == 0x17 && wire[sizeof(wire) - 1] == 0x17);
    CHECK(packetize(72, 1, 0, 1, 0, &count) && count == 2);
    /* A single parity shard recovers the entire, otherwise missing AU. */
    CHECK(ssm_rx_feed(shard_at(1), SSM_SHARD_BYTES) == SSM_READY);
    uint32_t bytes = UINT32_MAX, idr = UINT32_MAX, frame = UINT32_MAX;
    uint64_t pts = UINT64_MAX;
    CHECK(ssm_rx_poll(NULL, 0, &bytes, &idr, &frame, &pts) == SSM_ERR_CAPACITY);
    CHECK(bytes == 72 && idr == UINT32_MAX && frame == UINT32_MAX && pts == UINT64_MAX);
    CHECK(expect_au(72, 1, 0, 1));
    CHECK(feed(0) && feed(1) && expect_empty());
    CHECK(ssm_rx_take_idr_request() == SSM_OK);

    CHECK(packetize(80, 1, 55, 2, 2, &count));
    CHECK(feed(0));
    CHECK(ssm_rx_poll(NULL, 0, &bytes, &idr, &frame, &pts) == SSM_ERR_CAPACITY);
    CHECK(ssm_rx_close() == SSM_OK);  /* Close with both a borrowed DU and parity absent. */
    CHECK(ssm_rx_open(10) == SSM_OK);
    CHECK(expect_empty());
    CHECK(packetize(42, 0, 11, 1, 0, &count));
    CHECK(feed(0) && expect_empty());  /* No IDR in the new generation. */
    CHECK(packetize(80, 1, 12, 2, count, &count));
    CHECK(feed(0) && expect_au(80, 1, 12, 2));
    CHECK(ssm_rx_close() == SSM_OK);
    return true;
}

static bool test_tail_and_exact_pts(void) {
    const uint64_t pts[] = {1, 11, 12, 99, 100, 101, 47721858845ULL,
                            47721858845ULL + 1, 47721858845ULL + 20, SSM_MAX_PTS_US};
    uint32_t sequence = 65533;
    CHECK(ssm_rx_open(10) == SSM_OK);
    for (uint32_t i = 0; i < sizeof(pts) / sizeof(pts[0]); ++i) {
        const uint32_t bytes = 968 + i;
        const uint32_t frame = i + 1;
        const uint32_t idr = i == 0;
        uint32_t count;
        CHECK(packetize(bytes, idr, pts[i], frame, sequence, &count));
        if (count == 2) {
            CHECK(feed(1));  /* Only parity on one-shard frames. */
        } else {
            CHECK(count == 3 && feed(2) && feed(0));  /* Tail loss, parity arrives first. */
        }
        CHECK(expect_au(bytes, idr, pts[i], frame));
        CHECK(expect_empty());
        sequence += count;
    }
    CHECK(ssm_rx_close() == SSM_OK);
    return true;
}

static bool test_maximum_and_four_blocks(void) {
    uint32_t count = 0;
    CHECK(ssm_rx_open(8) == SSM_OK);
    CHECK(packetize(SSM_MAX_AU_BYTES, 1, 3000123, 1, 0, &count) && count == SSM_MAX_SHARDS);
    for (uint32_t i = 0; i < count;) {
        const uint32_t data = data_shards_at(i);
        CHECK(data == 212);
        CHECK((shard_at(i)[27] >> 6) == 3);
        /* Erase the first and last data shards of every block, then reorder
         * the other authenticated shards within each FEC block. */
        for (uint32_t j = 1; j + 1 < data; j += 2) {
            CHECK(feed(i + j));
        }
        for (uint32_t j = 2; j + 1 < data; j += 2) {
            CHECK(feed(i + j));
        }
        CHECK(feed(i + data) && feed(i + data + 1));
        i += 255;
    }
    CHECK(expect_au(SSM_MAX_AU_BYTES, 1, 3000123, 1));
    CHECK(expect_empty());
    CHECK(ssm_rx_close() == SSM_OK);

    memset(wire, 0x7c, sizeof(wire));
    CHECK(ssm_packetize(input, SSM_MAX_AU_BYTES + 1, 1, 3, 1, 0, wire,
                         sizeof(wire), &count) == SSM_ERR_DATA);
    CHECK(count == 0 && wire[0] == 0x7c && wire[sizeof(wire) - 1] == 0x7c);
    return true;
}

static bool test_metadata_validation(void) {
    uint32_t count;
    uint8_t other[SSM_SHARD_BYTES];
    CHECK(ssm_rx_open(8) == SSM_OK);
    CHECK(packetize(1145, 1, 15, 1, 0, &count));
    CHECK(count == 3);
    memcpy(other, shard_at(1), sizeof(other));
    CHECK(packetize(1145, 1, 17, 1, 0, &count));
    CHECK(ssm_rx_feed(shard_at(0), 1007) == SSM_ERR_DATA);
    CHECK(feed(0));
    CHECK(ssm_rx_feed(other, sizeof(other)) == SSM_ERR_DATA);

    memcpy(other, shard_at(1), sizeof(other));
    other[27] ^= 0x10;  /* Block index beyond block count. */
    CHECK(ssm_rx_feed(other, sizeof(other)) == SSM_ERR_DATA);
    memcpy(other, shard_at(1), sizeof(other));
    other[24] ^= 4;     /* Unjustified SOF. */
    CHECK(ssm_rx_feed(other, sizeof(other)) == SSM_ERR_DATA);
    memcpy(other, shard_at(1), sizeof(other));
    other[3] += 1;
    other[17] += 1;    /* RTP and SPI agree but conflict with established block. */
    CHECK(ssm_rx_feed(other, sizeof(other)) == SSM_ERR_DATA);
    memcpy(other, shard_at(1), sizeof(other));
    other[15] |= 0x7f;
    CHECK(ssm_rx_feed(other, sizeof(other)) == SSM_ERR_DATA);
    CHECK(feed(1) && expect_au(1145, 1, 17, 1) && expect_empty());
    CHECK(packetize(77, 0, 17, 2, 3, &count));  /* Same source PTS as the prior DU. */
    CHECK(ssm_rx_feed(shard_at(0), SSM_SHARD_BYTES) == SSM_ERR_DATA);
    CHECK(expect_empty());
    CHECK(ssm_rx_close() == SSM_OK);
    return true;
}

static bool test_idr_and_loss(void) {
    uint32_t count;
    CHECK(ssm_rx_open(8) == SSM_OK);
    CHECK(packetize(72, 1, 0, 1, 0, &count));
    CHECK(feed(0) && expect_au(72, 1, 0, 1));
    CHECK(packetize(2500, 0, 15, 2, 2, &count) && count == 4);
    CHECK(feed(1) && feed(3) && expect_empty());  /* Two erasures exceed one parity. */
    CHECK(packetize(64, 0, 16, 3, 6, &count));
    CHECK(feed(0) && expect_empty());  /* Dependent P suppressed after loss. */
    CHECK(ssm_rx_take_idr_request() == SSM_READY);
    CHECK(ssm_rx_take_idr_request() == SSM_OK);

    CHECK(packetize(70, 1, 19, 4, 8, &count));
    wire[35] = 1;  /* Pretend the validated actual IDR is an ordinary P. */
    CHECK(feed(0) && expect_empty());
    CHECK(ssm_rx_take_idr_request() == SSM_READY);
    CHECK(packetize(70, 0, 20, 5, 10, &count));
    wire[35] = 2;  /* Pretend an ordinary P is an IDR. */
    CHECK(feed(0) && expect_empty());
    CHECK(ssm_rx_take_idr_request() == SSM_READY);

    make_au(70, 1);
    input[sizeof(key_prefix) - 3] = 0x2a; /* CRA cannot open the IDR gate. */
    CHECK(ssm_packetize(input, 70, 1, 21, 6, 12, wire, sizeof(wire), &count) == SSM_ERR_DATA);
    make_au(70, 1);
    input[11] = 0x4e; /* Replace VPS with SEI. */
    CHECK(ssm_packetize(input, 70, 1, 21, 6, 12, wire, sizeof(wire), &count) == SSM_ERR_DATA);
    CHECK(packetize(73, 1, 22, 6, 12, &count));
    CHECK(feed(0) && expect_au(73, 1, 22, 6) && expect_empty());
    CHECK(ssm_rx_take_idr_request() == SSM_OK);
    CHECK(ssm_rx_close() == SSM_OK);
    return true;
}

static bool test_opus(void) {
    ssm_opus *enc = NULL, *dec = NULL, *encoder2 = NULL, *decoder2 = NULL;
    uint32_t delay = 0;
    CHECK(ssm_version() == 2);
    CHECK(ssm_opus_open(0, &enc, &delay) == SSM_ERR_CONFIG && !enc);
    CHECK(ssm_opus_open(SSM_OPUS_ENCODER, NULL, &delay) == SSM_ERR_CONFIG);
    CHECK(ssm_opus_open(SSM_OPUS_ENCODER, &enc, NULL) == SSM_ERR_CONFIG && !enc);
    CHECK(ssm_opus_open(SSM_OPUS_ENCODER, &enc, &delay) == SSM_OK && delay == 120);
    CHECK(ssm_opus_open(SSM_OPUS_DECODER, &enc, &delay) == SSM_ERR_STATE);
    delay = 0;
    CHECK(ssm_opus_open(SSM_OPUS_DECODER, &dec, &delay) == SSM_OK && delay == 120);
    CHECK(ssm_opus_open(SSM_OPUS_ENCODER, &encoder2, &delay) == SSM_OK);
    CHECK(ssm_opus_open(SSM_OPUS_DECODER, &decoder2, &delay) == SSM_OK);

    /* Two distinct triangle waves, 1 kHz left and 2 kHz right. */
    int16_t original[960], received[960];
    for (int i = 0; i < 480; ++i) {
        original[2*i] = (int16_t)((abs(i % 48 - 24) - 12) * 800);
        original[2*i+1] = (int16_t)((abs(i % 24 - 12) - 6) * 1200);
    }
    /* Exercise unaligned caller-owned PCM and a sentinel at each edge. */
    uint8_t storage[1922], pcm2[1920], packet[120], packet2[120];
    uint8_t *pcm = storage + 1;
    storage[0] = storage[1921] = 0x51;
    memcpy(pcm, original, sizeof(original));
    CHECK(ssm_opus_encode(dec, pcm, 1920, packet, 120) == SSM_ERR_STATE);
    CHECK(ssm_opus_encode(enc, NULL, 1920, packet, 120) == SSM_ERR_DATA);
    CHECK(ssm_opus_encode(enc, pcm, 1919, packet, 120) == SSM_ERR_DATA);
    CHECK(ssm_opus_encode(enc, pcm, 1921, packet, 120) == SSM_ERR_DATA);
    CHECK(ssm_opus_encode(enc, pcm, 1920, packet, 119) == SSM_ERR_DATA);
    CHECK(ssm_opus_encode(enc, pcm, 1920, packet, 120) == SSM_OK);
    CHECK(ssm_opus_decode(enc, packet, 120, pcm, 1920) == SSM_ERR_STATE);
    CHECK(ssm_opus_decode(dec, NULL, 120, pcm, 1920) == SSM_ERR_DATA);
    CHECK(ssm_opus_decode(dec, packet, 119, pcm, 1920) == SSM_ERR_DATA);
    CHECK(ssm_opus_decode(dec, packet, 121, pcm, 1920) == SSM_ERR_DATA);
    CHECK(ssm_opus_decode(dec, packet, 120, pcm, 1919) == SSM_ERR_DATA);
    CHECK(ssm_opus_decode(dec, packet, 120, pcm, 1921) == SSM_ERR_DATA);
    static const uint8_t bad[][120] = {
        {0xf0},             /* mono */
        {0xfc},             /* 20 ms */
        {0x74},             /* hybrid, not restricted low delay */
        {0xef, 2},          /* two 5 ms frames */
        {0xf7, 0x41, 117},  /* padding leaves an empty frame */
        {0xf7, 0x41, 118},  /* malformed padding */
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        CHECK(ssm_opus_decode(dec, bad[i], 120, pcm, 1920) == SSM_ERR_DATA);
    }
    CHECK(memcmp(pcm, original, 1920) == 0);
    CHECK(ssm_opus_decode(dec, packet, 120, pcm, 1920) == SSM_OK);
    CHECK(storage[0] == 0x51 && storage[1921] == 0x51);
    memcpy(received, pcm, 1920);
    for (int c = 0; c < 2; ++c) {
        int64_t error = 0, energy = 0;
        for (int j = c; j < 720; j += 2) {
            const int64_t diff = received[j + 240] - original[j];
            error += diff * diff;
            energy += original[j] * original[j];
        }
        CHECK(error * 10 < energy);  /* per-channel match after the 120-frame delay */
    }

    /* Errors above cannot affect the first frame. Both fresh instances must
     * produce identical results even while the original pair remains live. */
    CHECK(ssm_opus_encode(encoder2, (const uint8_t *)original, 1920, packet2, 120) == SSM_OK);
    CHECK(memcmp(packet, packet2, 120) == 0);
    CHECK(ssm_opus_decode(decoder2, packet2, 120, pcm2, 1920) == SSM_OK);
    CHECK(memcmp(pcm, pcm2, 1920) == 0);
    ssm_opus_close(&enc);
    ssm_opus_close(&enc);
    ssm_opus_close(&dec);
    CHECK(!enc && !dec);
    CHECK(ssm_opus_encode(enc, pcm, 1920, packet, 120) == SSM_ERR_STATE);
    CHECK(ssm_opus_decode(dec, packet, 120, pcm, 1920) == SSM_ERR_STATE);
    memset(pcm, 0, 1920);
    for (int i = 0; i < 40; ++i) {
        CHECK(ssm_opus_encode(encoder2, pcm, 1920, packet2, 120) == SSM_OK);
        CHECK(ssm_opus_decode(decoder2, packet2, 120, pcm2, 1920) == SSM_OK);
    }
    ssm_opus_close(&encoder2);
    ssm_opus_close(&decoder2);
    return true;
}

int main(void) {
    if (!test_lifecycle_and_capacity() || !test_tail_and_exact_pts() ||
        !test_maximum_and_four_blocks() || !test_metadata_validation() ||
        !test_idr_and_loss() || !test_opus()) {
        return EXIT_FAILURE;
    }
    puts("SSM wire, FEC, HEVC, PTS, Opus and lifecycle checks passed");
    return EXIT_SUCCESS;
}
