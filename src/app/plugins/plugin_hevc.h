#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** What plugin_hevc_shown() keeps of a stream's picture parameter sets. Zero before the first picture. */
typedef struct plugin_hevc_t {
    struct {
        bool output_flag;
        uint8_t extra_bits;
    } sets[64];
} plugin_hevc_t;

/**
 * Whether an H.265 access unit (Annex B) is a picture to look at. False for one that is only there for later pictures
 * to refer to (pic_output_flag 0): the decoder decodes it and returns nothing, so it is no frame of the stream's rate.
 * Anything that cannot be read counts as shown.
 */
bool plugin_hevc_shown(plugin_hevc_t *state, const uint8_t *data, size_t length);
