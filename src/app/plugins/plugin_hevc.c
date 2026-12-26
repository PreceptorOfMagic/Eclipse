#include "plugin_hevc.h"

/* ITU-T H.265, 7.3.1.1 (NAL units), 7.3.2.3.1 (picture parameter set) and 7.3.6.1 (slice segment header): every value
 * read here is within the first few bytes. */
#define NAL_PPS 34
#define NAL_IRAP_FIRST 16
#define NAL_IRAP_LAST 23
#define NAL_VCL_LAST 31

typedef struct {
    uint8_t bytes[24];
    unsigned size, bit;     /* in bits */
} bits_t;

/** The start of a NAL unit's payload, without its emulation prevention bytes. */
static bits_t payload(const uint8_t *data, size_t length) {
    bits_t bits = {.size = 0};
    unsigned zeros = 0, n = 0;
    for (size_t i = 0; i < length && n < sizeof(bits.bytes); ++i) {
        if (zeros >= 2 && data[i] == 3) {
            zeros = 0;
            continue;
        }
        if (zeros >= 2 && data[i] <= 1) {
            break;          /* the next start code */
        }
        zeros = data[i] == 0 ? zeros + 1 : 0;
        bits.bytes[n++] = data[i];
    }
    bits.size = n * 8;
    return bits;
}

/** @p count bits; past the end the reader is marked by bit > size. */
static unsigned take(bits_t *bits, unsigned count) {
    unsigned value = 0;
    while (count-- > 0) {
        value <<= 1;
        if (bits->bit < bits->size) {
            value |= (bits->bytes[bits->bit / 8] >> (7 - bits->bit % 8)) & 1u;
        }
        bits->bit++;
    }
    return value;
}

static unsigned take_golomb(bits_t *bits) {
    unsigned zeros = 0;
    while (zeros < 16 && bits->bit < bits->size && take(bits, 1) == 0) {
        zeros++;
    }
    return (1u << zeros) - 1 + take(bits, zeros);
}

bool plugin_hevc_shown(plugin_hevc_t *state, const uint8_t *data, size_t length) {
    for (size_t i = 0; i + 5 < length; ++i) {
        if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) {
            continue;
        }
        const unsigned type = (data[i + 3] >> 1) & 0x3F;
        bits_t bits = payload(data + i + 5, length - i - 5);
        if (type == NAL_PPS) {
            const unsigned id = take_golomb(&bits);
            take_golomb(&bits);     /* its sequence parameter set */
            take(&bits, 1);         /* dependent_slice_segments_enabled_flag */
            const bool output_flag = take(&bits, 1) != 0;
            const unsigned extra_bits = take(&bits, 3);
            if (id < 64 && bits.bit <= bits.size) {
                state->sets[id].output_flag = output_flag;
                state->sets[id].extra_bits = (uint8_t) extra_bits;
            }
        } else if (type <= NAL_VCL_LAST) {
            if (take(&bits, 1) == 0) {
                return true;        /* not the picture's first slice */
            }
            if (type >= NAL_IRAP_FIRST && type <= NAL_IRAP_LAST) {
                take(&bits, 1);     /* no_output_of_prior_pics_flag */
            }
            const unsigned id = take_golomb(&bits);
            if (id >= 64 || !state->sets[id].output_flag) {
                return true;
            }
            take(&bits, state->sets[id].extra_bits);
            take_golomb(&bits);     /* slice_type */
            return take(&bits, 1) != 0 || bits.bit > bits.size;
        }
        i += 4;
    }
    return true;
}
