#ifndef HDRSHOT_CAST_MOON_SSM_INTERNAL_H
#define HDRSHOT_CAST_MOON_SSM_INTERNAL_H

#include "ssm.h"

#include <stdbool.h>
#include <stddef.h>

enum {
    SSM_RTP_BYTES = 16,
    SSM_NV_BYTES = 16,
    SSM_SHARD_HEADER_BYTES = SSM_RTP_BYTES + SSM_NV_BYTES,
    SSM_PAYLOAD_BYTES = SSM_SHARD_BYTES - SSM_SHARD_HEADER_BYTES,
    SSM_SHORT_HEADER_BYTES = 8,
    SSM_FEC_PERCENT = 20,
    SSM_BLOCK_DATA_MAX = 212,
    SSM_BLOCKS_MAX = 4,
    SSM_BLOCK_SHARDS_MAX = 255
};

enum {
    SSM_SHORT_TYPE = 0x01,
    SSM_SHORT_PFRAME = 1,
    SSM_SHORT_IDR = 2,
    SSM_PIC_FLAG = 1,
    SSM_EOF_FLAG = 2,
    SSM_SOF_FLAG = 4,
    SSM_MULTI_FLAG = 0x10,
    SSM_RTP_HEADER = 0x90
};

typedef struct {
    uint32_t zeros;
    uint8_t nal_header[3];
    uint8_t nal_header_bytes;
    uint8_t parameter_sets;
    uint8_t picture_type;
    bool in_nal;
    bool has_aud;
    bool has_picture;
} SsmHevcScan;

bool ssm_hevc_scan(SsmHevcScan *scan, const uint8_t *data, size_t length);
bool ssm_hevc_finish(SsmHevcScan *scan, bool idr);
void ssm_fec_initialize(void);

static inline uint32_t ssm_parity_count(uint32_t data_count) {
    return (data_count * SSM_FEC_PERCENT + 99u) / 100u;
}

static inline uint16_t ssm_read_be16(const uint8_t *data) {
    return (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static inline uint32_t ssm_read_be32(const uint8_t *data) {
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16)
         | ((uint32_t)data[2] << 8) | data[3];
}

static inline uint16_t ssm_read_le16(const uint8_t *data) {
    return (uint16_t)(((uint16_t)data[1] << 8) | data[0]);
}

static inline uint32_t ssm_read_le32(const uint8_t *data) {
    return ((uint32_t)data[3] << 24) | ((uint32_t)data[2] << 16)
         | ((uint32_t)data[1] << 8) | data[0];
}

#endif
