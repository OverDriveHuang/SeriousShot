#ifndef HDRSHOT_CAST_MOON_SSM_H
#define HDRSHOT_CAST_MOON_SSM_H

#include <stdint.h>

#if defined(_WIN32)
#  if defined(SSM_BUILDING_LIBRARY)
#    define SSM_API __declspec(dllexport)
#  else
#    define SSM_API __declspec(dllimport)
#  endif
#  define SSM_CALL __cdecl
#else
#  define SSM_API __attribute__((visibility("default")))
#  define SSM_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SSM_ABI_VERSION 2u
#define SSM_SHARD_BYTES 1008u
#define SSM_MAX_SHARDS 1020u
#define SSM_MAX_AU_BYTES 827640u
#define SSM_MAX_PTS_US UINT64_C(9007199254740991)

enum ssm_result {
    SSM_OK = 0,
    SSM_READY = 1,
    SSM_ERR_CONFIG = -1,
    SSM_ERR_DATA = -2,
    SSM_ERR_MEMORY = -3,
    SSM_ERR_STATE = -4,
    SSM_ERR_CAPACITY = -5
};

SSM_API uint32_t SSM_CALL ssm_version(void);

/*
 * Each encoder or decoder belongs to one continuous authorized segment.
 * Pass a zero-initialized handle to open. Serialize use of each handle,
 * including close, which clears the handle and is safe to repeat. The delay
 * is the profile's encoder lookahead in sample frames, also for decoders.
 * One call transforms exactly 10 ms of interleaved stereo 48 kHz S16LE to
 * one 96 kb/s CBR packet or vice versa. Sizes in bytes must match exactly.
 */
#define SSM_OPUS_PCM_BYTES 1920u
#define SSM_OPUS_PACKET_BYTES 120u
typedef struct ssm_opus ssm_opus;
enum ssm_opus_role { SSM_OPUS_ENCODER = 1, SSM_OPUS_DECODER = 2 };
SSM_API int32_t SSM_CALL ssm_opus_open(
    uint32_t role, ssm_opus **handle, uint32_t *delay);
SSM_API int32_t SSM_CALL ssm_opus_encode(
    ssm_opus *handle, const uint8_t *pcm, uint32_t pcm_bytes,
    uint8_t *packet, uint32_t packet_bytes);
SSM_API int32_t SSM_CALL ssm_opus_decode(
    ssm_opus *handle, const uint8_t *packet, uint32_t packet_bytes,
    uint8_t *pcm, uint32_t pcm_bytes);
SSM_API void SSM_CALL ssm_opus_close(ssm_opus **handle);

/*
 * Synchronous and independent of the receiver. Supply a complete, contiguous
 * Annex B AU and a nonoverlapping output buffer. Frame numbers start at 1 per
 * media generation; the sequence starts at 0, advances by the returned
 * shard count (including parity), and wraps modulo 2^24. RTP uses its low 16. Capacity is in bytes.
 * SSM_OK writes all shards and their count. Failure writes no partial frame
 * and leaves shard_count zero. The caller owns both buffers.
 */
SSM_API int32_t SSM_CALL ssm_packetize(
    const uint8_t *au, uint32_t au_bytes, uint32_t idr, uint64_t pts_us,
    uint32_t frame, uint32_t first_sequence, uint8_t *shards,
    uint32_t shard_capacity, uint32_t *shard_count);

/*
 * A process has one receive instance, shared across these functions. Serialize
 * open, feed, poll, taking the IDR request, and close on one caller. Open accepts
 * 8 (HEVC Main SDR) or 10 (HEVC Main10 PQ). Feed only already authenticated
 * shards for the current generation. Feed copies input during the call.
 */
SSM_API int32_t SSM_CALL ssm_rx_open(uint32_t bit_depth);
SSM_API int32_t SSM_CALL ssm_rx_feed(const uint8_t *shard, uint32_t shard_bytes);

/*
 * On SSM_READY, writes the full AU, byte count, 0/1 IDR, frame number and
 * exact PTS. On SSM_OK the queue is empty. On SSM_ERR_CAPACITY writes the
 * required count, retains the pending frame for a retry and leaves other
 * outputs untouched. Caller owns output storage and drains after feed.
 */
SSM_API int32_t SSM_CALL ssm_rx_poll(
    uint8_t *au, uint32_t au_capacity, uint32_t *au_bytes, uint32_t *idr,
    uint32_t *frame, uint64_t *pts_us);

/* Consume a coalesced upstream request for a fresh IDR (1 if pending, else 0). */
SSM_API int32_t SSM_CALL ssm_rx_take_idr_request(void);
SSM_API int32_t SSM_CALL ssm_rx_close(void);

#ifdef __cplusplus
}
#endif
#endif
