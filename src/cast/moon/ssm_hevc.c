#include "ssm_internal.h"

/* Check the AU framing and random-access contract. The video decoder owns
 * SPS fields, color metadata and full picture syntax. */
static bool finish_nal(SsmHevcScan *scan) {
    if (!scan->in_nal) {
        return true;
    }
    if (scan->nal_header_bytes < 3 || (scan->nal_header[0] & 0x81u) ||
        (scan->nal_header[1] & 0xf8u) || !(scan->nal_header[1] & 7u)) {
        return false;
    }

    const uint8_t type = (uint8_t)(scan->nal_header[0] >> 1);
    if (type >= 32u && type <= 34u) {
        if (scan->has_picture) {
            return false;
        }
        scan->parameter_sets |= (uint8_t)(1u << (type - 32u));
        return true;
    }
    if (type == 35u) {
        if (scan->has_aud || scan->has_picture) {
            return false;
        }
        scan->has_aud = true;
        return true;
    }
    if (type >= 36u && type <= 40u) {
        return true;
    }

    const bool idr = type == 19u || type == 20u;
    if (!idr && type > 9u) {
        return false;
    }

    const bool first_slice = (scan->nal_header[2] & 0x80u) != 0;
    if (!scan->has_picture) {
        if (!first_slice || (idr && scan->parameter_sets != 7u)) {
            return false;
        }
        scan->picture_type = type;
        scan->has_picture = true;
    } else if (first_slice || type != scan->picture_type) {
        return false;
    }
    return true;
}

bool ssm_hevc_scan(SsmHevcScan *scan, const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        const uint8_t value = data[i];
        if (value == 0) {
            ++scan->zeros;
            continue;
        }
        if (value == 1 && scan->zeros >= 2) {
            if (!finish_nal(scan)) {
                return false;
            }
            scan->in_nal = true;
            scan->nal_header_bytes = 0;
        } else {
            if (!scan->in_nal) {
                return false;
            }
            while (scan->zeros && scan->nal_header_bytes < sizeof(scan->nal_header)) {
                scan->nal_header[scan->nal_header_bytes++] = 0;
                --scan->zeros;
            }
            if (scan->nal_header_bytes < sizeof(scan->nal_header)) {
                scan->nal_header[scan->nal_header_bytes++] = value;
            }
        }
        scan->zeros = 0;
    }
    return true;
}

bool ssm_hevc_finish(SsmHevcScan *scan, bool idr) {
    return finish_nal(scan) && scan->has_picture &&
           (scan->picture_type == 19u || scan->picture_type == 20u) == idr;
}
