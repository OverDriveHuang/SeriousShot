#include "ssm_internal.h"

#include <rs.h>
#include <stdlib.h>
#include <string.h>

static void write_be16(uint8_t *data, uint16_t value) {
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)value;
}

static void write_be32(uint8_t *data, uint32_t value) {
    data[0] = (uint8_t)(value >> 24);
    data[1] = (uint8_t)(value >> 16);
    data[2] = (uint8_t)(value >> 8);
    data[3] = (uint8_t)value;
}

static void write_le16(uint8_t *data, uint16_t value) {
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
}

static void write_le32(uint8_t *data, uint32_t value) {
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
    data[2] = (uint8_t)(value >> 16);
    data[3] = (uint8_t)(value >> 24);
}

uint32_t SSM_CALL ssm_version(void) {
    return SSM_ABI_VERSION;
}

int32_t SSM_CALL ssm_packetize(
    const uint8_t *au, uint32_t au_bytes, uint32_t idr, uint64_t pts_us,
    uint32_t frame, uint32_t first_sequence, uint8_t *shards,
    uint32_t shard_capacity, uint32_t *shard_count) {
    if (!shard_count) {
        return SSM_ERR_CONFIG;
    }
    *shard_count = 0;
    if (!au || !shards || idr > 1 || !frame) {
        return SSM_ERR_CONFIG;
    }
    if (!au_bytes || au_bytes > SSM_MAX_AU_BYTES || pts_us > SSM_MAX_PTS_US) {
        return SSM_ERR_DATA;
    }

    const uint32_t payload_bytes = au_bytes + SSM_SHORT_HEADER_BYTES;
    const uint32_t total_data = (payload_bytes + SSM_PAYLOAD_BYTES - 1u) / SSM_PAYLOAD_BYTES;
    const uint32_t blocks = (total_data + SSM_BLOCK_DATA_MAX - 1u) / SSM_BLOCK_DATA_MAX;
    const uint32_t block_size = (total_data + blocks - 1u) / blocks;
    const uint32_t last_block_size = total_data - block_size * (blocks - 1u);
    const uint32_t total_shards = total_data + (blocks - 1u) * ssm_parity_count(block_size)
                               + ssm_parity_count(last_block_size);
    const uint32_t total_bytes = total_shards * SSM_SHARD_BYTES;
    if (shard_capacity < total_bytes) {
        return SSM_ERR_CAPACITY;
    }

    SsmHevcScan scan = {0};
    if (!ssm_hevc_scan(&scan, au, au_bytes) || !ssm_hevc_finish(&scan, idr != 0)) {
        return SSM_ERR_DATA;
    }

    ssm_fec_initialize();
    reed_solomon *fec = reed_solomon_new((int)block_size, (int)ssm_parity_count(block_size));
    reed_solomon *last_fec = fec;
    if (last_block_size != block_size) {
        last_fec = reed_solomon_new((int)last_block_size, (int)ssm_parity_count(last_block_size));
    }
    if (!fec || !last_fec) {
        if (last_fec != fec) {
            reed_solomon_release(last_fec);
        }
        reed_solomon_release(fec);
        return SSM_ERR_MEMORY;
    }

    uint8_t short_header[SSM_SHORT_HEADER_BYTES] = {SSM_SHORT_TYPE};
    short_header[3] = idr ? SSM_SHORT_IDR : SSM_SHORT_PFRAME;
    const uint16_t tail = (uint16_t)(payload_bytes % SSM_PAYLOAD_BYTES);
    write_le16(short_header + 4, tail ? tail : SSM_PAYLOAD_BYTES);
    const uint64_t scaled_pts = pts_us * 9u;
    const uint64_t ticks = scaled_pts / 100u;
    const uint32_t pts_extension =
        (uint32_t)((ticks >> 32) << 7) | (uint32_t)(scaled_pts % 100u);

    memset(shards, 0, total_bytes);
    uint32_t next_shard = 0;
    uint32_t au_offset = 0;
    for (uint32_t block = 0; block < blocks; ++block) {
        const bool last = block + 1u == blocks;
        const uint32_t data_count = last ? last_block_size : block_size;
        const uint32_t block_shards = data_count + ssm_parity_count(data_count);
        const uint8_t block_field = (uint8_t)((block << 4) | ((blocks - 1u) << 6));
        uint8_t *rows[SSM_BLOCK_SHARDS_MAX];

        for (uint32_t index = 0; index < block_shards; ++index) {
            rows[index] = shards + (next_shard + index) * SSM_SHARD_BYTES;
        }

        for (uint32_t index = 0; index < data_count; ++index) {
            uint8_t *shard = rows[index];
            write_le32(shard + 16, (first_sequence + next_shard + index) << 8);
            write_le32(shard + 20, frame);
            shard[24] = (uint8_t)(SSM_PIC_FLAG
                               | (index == 0 ? SSM_SOF_FLAG : 0)
                               | (index + 1u == data_count ? SSM_EOF_FLAG : 0));
            shard[26] = SSM_MULTI_FLAG;
            shard[27] = block_field;

            uint8_t *payload = shard + SSM_SHARD_HEADER_BYTES;
            uint32_t room = SSM_PAYLOAD_BYTES;
            if (next_shard == 0 && index == 0) {
                memcpy(payload, short_header, SSM_SHORT_HEADER_BYTES);
                payload += SSM_SHORT_HEADER_BYTES;
                room -= SSM_SHORT_HEADER_BYTES;
            }
            const uint32_t remaining = au_bytes - au_offset;
            const uint32_t copy_bytes = remaining < room ? remaining : room;
            memcpy(payload, au + au_offset, copy_bytes);
            au_offset += copy_bytes;
        }

        /* Match Sunshine: compute parity before stamping the per-datagram
         * routing fields which Moonlight restores when needed. */
        reed_solomon_encode(last ? last_fec : fec, rows, (int)block_shards, SSM_SHARD_BYTES);
        for (uint32_t index = 0; index < block_shards; ++index) {
            uint8_t *shard = rows[index];
            shard[0] = SSM_RTP_HEADER;
            write_be16(shard + 2, (uint16_t)(first_sequence + next_shard + index));
            write_be32(shard + 4, (uint32_t)ticks);
            write_be32(shard + 12, pts_extension);
            write_le32(shard + 20, frame);
            shard[27] = block_field;
            write_le32(shard + 28, (data_count << 22) | (index << 12) | (SSM_FEC_PERCENT << 4));
        }
        next_shard += block_shards;
    }

    if (last_fec != fec) {
        reed_solomon_release(last_fec);
    }
    reed_solomon_release(fec);
    *shard_count = total_shards;
    return SSM_OK;
}
