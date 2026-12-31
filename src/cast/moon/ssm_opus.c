#include "ssm.h"

#include <opus.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum { RATE = 48000, CHANNELS = 2, FRAMES = 480, LOOKAHEAD = 120 };

struct ssm_opus {
    OpusEncoder *encoder;
    OpusDecoder *decoder;
};

void SSM_CALL ssm_opus_close(ssm_opus **handle) {
    if (handle && *handle) {
        ssm_opus *state = *handle;
        *handle = NULL;
        if (state->encoder) opus_encoder_destroy(state->encoder);
        if (state->decoder) opus_decoder_destroy(state->decoder);
        free(state);
    }
}

int32_t SSM_CALL ssm_opus_open(uint32_t role, ssm_opus **handle, uint32_t *delay) {
    const uint16_t little_endian = 1;
    if (!handle || !delay || (role != SSM_OPUS_ENCODER && role != SSM_OPUS_DECODER) ||
        *(const uint8_t *)&little_endian != 1 || strcmp(opus_get_version_string(), "libopus 1.6.1")) {
        return SSM_ERR_CONFIG;
    }
    if (*handle) return SSM_ERR_STATE;
    ssm_opus *state = calloc(1, sizeof(*state));
    if (!state) return SSM_ERR_MEMORY;
    int error;
    opus_int32 lookahead = LOOKAHEAD;
    if (role == SSM_OPUS_ENCODER) {
        OpusEncoder *enc = opus_encoder_create(RATE, CHANNELS, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
        state->encoder = enc;
        if (enc && error == OPUS_OK &&
            (opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000)) != OPUS_OK ||
             opus_encoder_ctl(enc, OPUS_SET_VBR(0)) != OPUS_OK ||
             opus_encoder_ctl(enc, OPUS_SET_DTX(0)) != OPUS_OK ||
             opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(0)) != OPUS_OK ||
             opus_encoder_ctl(enc, OPUS_SET_FORCE_CHANNELS(CHANNELS)) != OPUS_OK ||
             opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&lookahead)) != OPUS_OK ||
             lookahead != LOOKAHEAD)) {
            error = OPUS_BAD_ARG;
        }
    } else {
        state->decoder = opus_decoder_create(RATE, CHANNELS, &error);
    }
    if (error != OPUS_OK || (!state->encoder && !state->decoder)) {
        ssm_opus_close(&state);
        return error == OPUS_ALLOC_FAIL ? SSM_ERR_MEMORY : SSM_ERR_CONFIG;
    }
    *handle = state;
    *delay = (uint32_t)lookahead;
    return SSM_OK;
}

static bool valid_packet(const uint8_t *packet) {
    opus_int16 sizes[48];
    /* Restricted low delay uses CELT. Parse the framing too, including
     * legal single-frame padding on silence. Empty frames imply loss. */
    return (packet[0] & 0x80) && opus_packet_get_nb_channels(packet) == CHANNELS &&
           opus_packet_get_samples_per_frame(packet, RATE) == FRAMES &&
           opus_packet_parse(packet, SSM_OPUS_PACKET_BYTES, NULL, NULL, sizes, NULL) == 1 &&
           sizes[0] > 1;
}

int32_t SSM_CALL ssm_opus_encode(ssm_opus *handle, const uint8_t *pcm, uint32_t pcm_bytes,
                                 uint8_t *packet, uint32_t packet_bytes) {
    if (!handle || !handle->encoder) return SSM_ERR_STATE;
    if (!pcm || !packet || pcm_bytes != SSM_OPUS_PCM_BYTES || packet_bytes != SSM_OPUS_PACKET_BYTES) {
        return SSM_ERR_DATA;
    }
    /* External byte buffers have no alignment guarantee. */
    opus_int16 samples[FRAMES * CHANNELS];
    memcpy(samples, pcm, sizeof(samples));
    int bytes = opus_encode(handle->encoder, samples, FRAMES, packet, SSM_OPUS_PACKET_BYTES);
    if (bytes != SSM_OPUS_PACKET_BYTES || !valid_packet(packet)) return SSM_ERR_DATA;
    return SSM_OK;
}

int32_t SSM_CALL ssm_opus_decode(ssm_opus *handle, const uint8_t *packet, uint32_t packet_bytes,
                                 uint8_t *pcm, uint32_t pcm_bytes) {
    if (!handle || !handle->decoder) return SSM_ERR_STATE;
    if (!packet || !pcm || packet_bytes != SSM_OPUS_PACKET_BYTES || pcm_bytes != SSM_OPUS_PCM_BYTES ||
        !valid_packet(packet)) return SSM_ERR_DATA;
    opus_int16 samples[FRAMES * CHANNELS];
    if (opus_decode(handle->decoder, packet, SSM_OPUS_PACKET_BYTES, samples, FRAMES, 0) != FRAMES) {
        return SSM_ERR_DATA;
    }
    memcpy(pcm, samples, sizeof(samples));
    return SSM_OK;
}
