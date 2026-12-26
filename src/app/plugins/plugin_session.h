/*
 * Runs one session-provider/1 plugin: the plugin owns the connection (for co-op, both of them) and hands over finished
 * compressed pictures and sound; the app plays them and reports input. This is the app's side of the SDK's
 * runtime/stream-providers.md, which the SDK only implements inside its own player.
 *
 * Everything runs on the thread that calls plugin_session_run(), as the contract requires, except the input reports
 * (plugin_input.h). It knows nothing of the app: what to do with pictures, sound and messages is the sink's.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "plugin_json.h"
#include "stream_compat.h"
#include "stream_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Encoding of the messages a provider sends to "data-output" for the app itself. See README.md. */
#define PLUGIN_EVENT_ENCODING "application/x-eclipse-event+json"

typedef struct plugin_stream_t {
    bool video;
    int width, height, fps;
    /** The SDK's profile name, such as "hevc10-hdr"; and moonlight-common-c's VIDEO_FORMAT_* for it. */
    char profile[32];
    int format;
    bool hdr;
    bool contacts;
    /** Zero when the reply did not announce the sound's format: it is then known at the first block. */
    int audio_rate, audio_channels;
} plugin_stream_t;

typedef struct plugin_picture_t {
    const uint8_t *data;
    size_t length;
    uint32_t sequence;
    uint64_t source_us;     /**< stream clock, 0 unknown */
    uint64_t receive_us, reassembled_us;    /**< plugin_session_now_us() clock */
    bool independent;
} plugin_picture_t;

typedef struct plugin_sink_t {
    void *context;
    /** Polled between and during the provider's calls: the user or the app ended the session. */
    bool (*stopped)(void *context);
    /** Called about every 5 ms while the session runs. */
    void (*tick)(void *context);
    /** The session is ending and the user asked for the apps on the hosts to be closed too, not left running. */
    bool (*quitting)(void *context);
    /** The negotiated stream, before the provider starts. False ends the session. */
    bool (*prepare)(void *context, const plugin_stream_t *stream);
    /** The provider is connected; its pictures may come from now on, or may already have. */
    void (*connected)(void *context);
    /** 0 accepted, 1 the decoder needs an independent picture, -1 it cannot go on. */
    int (*picture)(void *context, const plugin_picture_t *picture);
    /** One complete block of interleaved signed 16-bit PCM. 0 accepted, 1 dropped, -1 failed. */
    int (*sound)(void *context, const int16_t *samples, int frames, int channels, int rate);
    bool (*sound_clock)(void *context, M7AudioClockV1 *clock);
    /** A pulse of 1 to 250 ms on the controller in use. */
    void (*pulse)(void *context, uint16_t low, uint16_t high, uint16_t duration_ms);
    /** A valid JSON object sent with PLUGIN_EVENT_ENCODING. False if it makes no sense. */
    bool (*message)(void *context, plugin_json_value_t message);
} plugin_sink_t;

typedef enum plugin_result_t {
    PLUGIN_ENDED,           /**< the other side ended it cleanly, or the sink's stopped() did */
    PLUGIN_NOT_AVAILABLE,   /**< no provider could be opened */
    PLUGIN_REFUSED,         /**< authorize or negotiate failed: nothing was started */
    PLUGIN_UNSUPPORTED,     /**< the reply asks for something this app cannot play */
    PLUGIN_NOT_STARTED,     /**< prepare or start failed */
    PLUGIN_FAILED,          /**< it was running and broke */
} plugin_result_t;

/** @p request: the JSON a host provider's "authorize" and a session provider's "negotiate" receive. */
plugin_result_t plugin_session_run(const char *request, size_t length, const plugin_sink_t *sink);

/** The clock of stream-io's now_us: monotonic microseconds. */
uint64_t plugin_session_now_us(void);

/** Reads a negotiation reply. Exposed for the tests. */
bool plugin_session_read_reply(const char *reply, size_t length, plugin_stream_t *out);

#ifdef __cplusplus
}
#endif
