#include "Limelight-internal.h"
#include "ssm_internal.h"

#include <stddef.h>

enum { DECODE_QUEUE_MAX = 15, METADATA_SLOTS = DECODE_QUEUE_MAX + 2 };

typedef struct {
    uint32_t frame;
    uint64_t pts_us;
    uint32_t timestamp;
    uint32_t stream_index;
    uint16_t sequence;
    uint16_t data_count;
    uint16_t index;
    uint8_t block;
    uint8_t blocks;
    bool parity;
} Shard;

typedef struct {
    uint32_t stream_base;
    uint16_t sequence_base;
    uint16_t data_count;
    bool has_stream_base;
} BlockMetadata;

typedef struct {
    uint32_t frame;
    uint64_t pts_us;
    uint32_t timestamp;
    uint8_t blocks;
    bool queued;
    BlockMetadata block[SSM_BLOCKS_MAX];
} FrameMetadata;

typedef struct {
    RTP_VIDEO_QUEUE rtp;
    FrameMetadata metadata[METADATA_SLOTS];
    VIDEO_FRAME_HANDLE pending_handle;
    PDECODE_UNIT pending_du;
    uint32_t last_frame;
    uint64_t last_pts_us;
    bool open;
    bool saw_shard;
    bool request_idr;
} Receiver;

int AppVersionQuad[4] = {7, 1, 450, -1};
STREAM_CONFIGURATION StreamConfig;
DECODER_RENDERER_CALLBACKS VideoCallbacks;
int NegotiatedVideoFormat;
/* Moonlight's NULL callback writes to stdout, which carries worker IPC. */
static void discard_moon_log(const char *format, ...) {
    (void)format;
}
LiLogMessage LogMessageCb = discard_moon_log;

static Receiver receiver;

_Static_assert(sizeof(RTP_PACKET) == 12, "Unexpected Moonlight RTP layout");
_Static_assert(sizeof(NV_VIDEO_PACKET) == SSM_NV_BYTES, "Unexpected Moonlight NV video layout");
_Static_assert(MAX_RTP_HEADER_SIZE == SSM_RTP_BYTES, "Unexpected RTP extension layout");
_Static_assert(SSM_SHARD_BYTES % _Alignof(RTPV_QUEUE_ENTRY) == 0, "Misaligned Moonlight FEC entry");

int ssm_initialize_video_depacketizer(void);

static FrameMetadata *find_metadata(uint32_t frame, bool reserve) {
    FrameMetadata *empty = NULL;
    for (unsigned i = 0; i < METADATA_SLOTS; ++i) {
        FrameMetadata *meta = &receiver.metadata[i];
        if (meta->frame == frame) {
            return meta;
        }
        if (!meta->frame && !empty) {
            empty = meta;
        }
    }
    return reserve ? empty : NULL;
}

bool isReferenceFrameInvalidationEnabled(void) {
    return false;
}

bool LiGetCurrentHostDisplayHdrMode(void) {
    return NegotiatedVideoFormat == VIDEO_FORMAT_H265_MAIN10;
}

void LiRequestIdrFrame(void) {
    receiver.request_idr = true;
}

void notifyKeyFrameReceived(void) {
    receiver.request_idr = false;
}

void connectionReceivedCompleteFrame(uint32_t frame, bool is_ltr) {
    (void)is_ltr;
    FrameMetadata *meta = find_metadata(frame, false);
    if (meta) {
        meta->queued = true;
    }
}

void connectionDetectedFrameLoss(uint32_t first, uint32_t last) {
    (void)first;
    (void)last;
    LiRequestIdrFrame();
}

void connectionSawFrame(uint32_t frame) {
    (void)frame;
}

void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS status) {
    (void)status;
}

static bool parse_shard(const uint8_t *data, Shard *shard) {
    const uint32_t fec = ssm_read_le32(data + 28);
    shard->frame = ssm_read_le32(data + 20);
    shard->sequence = ssm_read_be16(data + 2);
    shard->timestamp = ssm_read_be32(data + 4);
    shard->data_count = (uint16_t)(fec >> 22);
    shard->index = (uint16_t)((fec >> 12) & 1023u);
    shard->block = (uint8_t)((data[27] >> 4) & 3u);
    shard->blocks = (uint8_t)((data[27] >> 6) + 1u);
    shard->parity = shard->index >= shard->data_count;

    if (data[0] != SSM_RTP_HEADER || data[1] != 0 || ssm_read_be32(data + 8) != 0 ||
        (data[27] & 15u) || shard->block >= shard->blocks || !shard->frame ||
        !shard->data_count || shard->data_count > SSM_BLOCK_DATA_MAX ||
        (fec & 0xfffu) != (SSM_FEC_PERCENT << 4) ||
        shard->index >= shard->data_count + ssm_parity_count(shard->data_count)) {
        return false;
    }

    if (!shard->parity) {
        const uint32_t stream_field = ssm_read_le32(data + 16);
        shard->stream_index = stream_field >> 8;
        const uint8_t flags = (uint8_t)(SSM_PIC_FLAG
            | (shard->index == 0 ? SSM_SOF_FLAG : 0)
            | (shard->index + 1u == shard->data_count ? SSM_EOF_FLAG : 0));
        if ((stream_field & 0xffu) || (uint16_t)shard->stream_index != shard->sequence ||
            data[24] != flags || data[25] != 0 || data[26] != SSM_MULTI_FLAG) {
            return false;
        }
        if (shard->block == 0 && shard->index == 0) {
            const uint8_t *header = data + SSM_SHARD_HEADER_BYTES;
            const uint16_t tail = ssm_read_le16(header + 4);
            if (header[0] != SSM_SHORT_TYPE ||
                (header[3] != SSM_SHORT_IDR && header[3] != SSM_SHORT_PFRAME) ||
                header[6] || header[7] || !tail || tail > SSM_PAYLOAD_BYTES ||
                (shard->blocks == 1 && shard->data_count == 1 && tail <= SSM_SHORT_HEADER_BYTES)) {
                return false;
            }
        }
    }

    const uint32_t extension = ssm_read_be32(data + 12);
    const uint32_t remainder = extension & 127u;
    const uint64_t ticks = ((uint64_t)(extension >> 7) << 32) | shard->timestamp;
    const uint64_t scaled = ticks * 100u + remainder;
    shard->pts_us = scaled / 9u;
    return remainder < 100u && scaled % 9u == 0 && shard->pts_us <= SSM_MAX_PTS_US;
}

static bool accept_metadata(FrameMetadata *meta, const Shard *shard) {
    if (meta->frame && (meta->pts_us != shard->pts_us ||
        meta->timestamp != shard->timestamp || meta->blocks != shard->blocks)) {
        return false;
    }

    BlockMetadata *block = &meta->block[shard->block];
    const uint16_t sequence_base = (uint16_t)(shard->sequence - shard->index);
    const uint32_t stream_base = (shard->stream_index - shard->index) & 0xffffffu;
    if (block->data_count && (block->data_count != shard->data_count ||
        block->sequence_base != sequence_base)) {
        return false;
    }
    if (!shard->parity && block->has_stream_base && block->stream_base != stream_base) {
        return false;
    }
    if (shard->block > 0) {
        const BlockMetadata *prior = block - 1;
        if (prior->data_count) {
            const uint32_t prior_shards = prior->data_count + ssm_parity_count(prior->data_count);
            if ((uint16_t)(prior->sequence_base + prior_shards) != sequence_base ||
                (!shard->parity && prior->has_stream_base &&
                 ((prior->stream_base + prior_shards) & 0xffffffu) != stream_base)) {
                return false;
            }
        }
    }

    meta->frame = shard->frame;
    meta->pts_us = shard->pts_us;
    meta->timestamp = shard->timestamp;
    meta->blocks = shard->blocks;
    block->data_count = shard->data_count;
    block->sequence_base = sequence_base;
    if (!shard->parity) {
        block->stream_base = stream_base;
        block->has_stream_base = true;
    }
    return true;
}

int32_t SSM_CALL ssm_rx_open(uint32_t bit_depth) {
    if (receiver.open) {
        return SSM_ERR_STATE;
    }
    if (bit_depth != 8 && bit_depth != 10) {
        return SSM_ERR_CONFIG;
    }

    ssm_fec_initialize();
    NegotiatedVideoFormat = bit_depth == 8 ? VIDEO_FORMAT_H265 : VIDEO_FORMAT_H265_MAIN10;
    StreamConfig.packetSize = (int)(SSM_SHARD_BYTES - SSM_RTP_BYTES);
    StreamConfig.colorSpace = bit_depth == 8 ? COLORSPACE_REC_709 : COLORSPACE_REC_2020;
    if (ssm_initialize_video_depacketizer() != 0) {
        return SSM_ERR_MEMORY;
    }
    RtpvInitializeQueue(&receiver.rtp);
    receiver.open = true;
    return SSM_OK;
}

static int32_t receive_status(void) {
    return receiver.pending_du || LiGetPendingVideoFrames() > 0 ? SSM_READY : SSM_OK;
}

int32_t SSM_CALL ssm_rx_feed(const uint8_t *data, uint32_t length) {
    if (!receiver.open) {
        return SSM_ERR_STATE;
    }
    if (!data || length != SSM_SHARD_BYTES) {
        return SSM_ERR_DATA;
    }
    Shard shard = {0};
    if (!parse_shard(data, &shard)) {
        return SSM_ERR_DATA;
    }

    const uint32_t current_frame = RtpvGetCurrentFrameNumber(&receiver.rtp);
    if (!current_frame) {
        return SSM_ERR_STATE;
    }
    if (shard.frame < current_frame ||
        (shard.frame == current_frame && shard.block < receiver.rtp.multiFecCurrentBlockNumber)) {
        return receive_status();
    }
    if (shard.frame - current_frame > UINT32_MAX / 2u ||
        (shard.frame > receiver.last_frame && receiver.last_frame &&
         shard.pts_us <= receiver.last_pts_us)) {
        return SSM_ERR_DATA;
    }
    if (LiGetPendingVideoFrames() >= DECODE_QUEUE_MAX) {
        return SSM_ERR_STATE;
    }

    PRTP_PACKET packet = malloc(SSM_SHARD_BYTES + sizeof(RTPV_QUEUE_ENTRY));
    if (!packet) {
        return SSM_ERR_MEMORY;
    }
    FrameMetadata *meta = find_metadata(shard.frame, true);
    if (!meta || !accept_metadata(meta, &shard)) {
        free(packet);
        return meta ? SSM_ERR_DATA : SSM_ERR_STATE;
    }

    memcpy(packet, data, length);
    packet->sequenceNumber = shard.sequence;
    packet->timestamp = shard.timestamp;
    packet->ssrc = 0;

    if (!receiver.saw_shard) {
        /* Seed Moonlight's 16-bit window from the first authenticated block.
         * This also allows a legal initial sequence near RTP rollover. */
        receiver.rtp.nextContiguousSequenceNumber = (uint16_t)(shard.sequence - shard.index);
        receiver.saw_shard = true;
    }
    PRTPV_QUEUE_ENTRY entry = (PRTPV_QUEUE_ENTRY)((uint8_t *)packet + SSM_SHARD_BYTES);
    if (RtpvAddPacket(&receiver.rtp, packet, (int)length, entry) != RTPF_RET_QUEUED) {
        free(packet);
    }

    const uint32_t next_frame = RtpvGetCurrentFrameNumber(&receiver.rtp);
    for (unsigned i = 0; i < METADATA_SLOTS; ++i) {
        FrameMetadata *candidate = &receiver.metadata[i];
        if (!candidate->queued && candidate->frame != next_frame) {
            memset(candidate, 0, sizeof(*candidate));
        }
    }
    return receive_status();
}

static int32_t reject_pending_frame(void) {
    LiCompleteVideoFrame(receiver.pending_handle, DR_NEED_IDR);
    receiver.pending_handle = NULL;
    receiver.pending_du = NULL;
    for (unsigned i = 0; i < METADATA_SLOTS; ++i) {
        if (receiver.metadata[i].queued) {
            memset(&receiver.metadata[i], 0, sizeof(receiver.metadata[i]));
        }
    }
    return SSM_ERR_DATA;
}

int32_t SSM_CALL ssm_rx_poll(
    uint8_t *au, uint32_t capacity, uint32_t *au_bytes, uint32_t *idr,
    uint32_t *frame, uint64_t *pts_us) {
    if (!receiver.open) {
        return SSM_ERR_STATE;
    }
    if (!au_bytes || !idr || !frame || !pts_us || (!au && capacity)) {
        return SSM_ERR_CONFIG;
    }
    *au_bytes = 0;
    if (!receiver.pending_du &&
        !LiPollNextVideoFrame(&receiver.pending_handle, &receiver.pending_du)) {
        return SSM_OK;
    }

    const PDECODE_UNIT du = receiver.pending_du;
    const uint32_t frame_number = (uint32_t)du->frameNumber;
    FrameMetadata *meta = find_metadata(frame_number, false);
    if (!meta || !meta->queued || du->rtpTimestamp != meta->timestamp ||
        (receiver.last_frame && (frame_number <= receiver.last_frame ||
         meta->pts_us <= receiver.last_pts_us)) ||
        du->fullLength <= 0 || (uint32_t)du->fullLength > SSM_MAX_AU_BYTES ||
        (du->frameType != FRAME_TYPE_IDR && du->frameType != FRAME_TYPE_PFRAME)) {
        return reject_pending_frame();
    }

    const uint32_t size = (uint32_t)du->fullLength;
    if (capacity < size) {
        *au_bytes = size;
        return SSM_ERR_CAPACITY;
    }
    uint32_t copied = 0;
    for (PLENTRY chunk = du->bufferList; chunk; chunk = chunk->next) {
        if (!chunk->data || chunk->length <= 0 || (uint32_t)chunk->length > size - copied) {
            return reject_pending_frame();
        }
        memcpy(au + copied, chunk->data, (size_t)chunk->length);
        copied += (uint32_t)chunk->length;
    }
    if (copied != size) {
        return reject_pending_frame();
    }

    *au_bytes = size;
    *idr = du->frameType == FRAME_TYPE_IDR;
    *frame = frame_number;
    *pts_us = meta->pts_us;
    receiver.last_frame = frame_number;
    receiver.last_pts_us = meta->pts_us;
    memset(meta, 0, sizeof(*meta));
    LiCompleteVideoFrame(receiver.pending_handle, DR_OK);
    receiver.pending_handle = NULL;
    receiver.pending_du = NULL;
    return SSM_READY;
}

int32_t SSM_CALL ssm_rx_take_idr_request(void) {
    if (!receiver.open) {
        return SSM_ERR_STATE;
    }
    const int32_t result = receiver.request_idr ? SSM_READY : SSM_OK;
    receiver.request_idr = false;
    return result;
}

int32_t SSM_CALL ssm_rx_close(void) {
    if (!receiver.open) {
        return SSM_ERR_STATE;
    }
    receiver.open = false;
    if (receiver.pending_handle) {
        LiCompleteVideoFrame(receiver.pending_handle, DR_OK);
    }
    stopVideoDepacketizer();
    destroyVideoDepacketizer();
    RtpvCleanupQueue(&receiver.rtp);
    memset(&receiver, 0, sizeof(receiver));
    return SSM_OK;
}
