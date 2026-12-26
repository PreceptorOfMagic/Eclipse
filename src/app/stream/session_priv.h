#pragma once

#include "config.h"
#include <SDL_thread.h>
#include "ss4s.h"
#include "client.h"
#include "app_settings.h"
#include "stream/input/session_input.h"
#include "stream/session.h"
#include "embed_wrapper.h"

typedef struct app_t app_t;

struct session_t {
    session_config_t config;

    app_t *app;

    STREAMING_STATE state;
    int display_width, display_height;

    stream_input_t input;
    /* SERVER_DATA and CONFIGURATION is cloned rather than referenced */
    SERVER_DATA *server;
    int app_id;
    char *app_name;
    bool interrupted;
    bool quitapp;
    /* SUPPORT LOGS: why the stream stopped (session_interrupt) and moonlight's code when the connection died
     * (connection_terminated), said in words at the end of the session (session_worker.c). */
    streaming_interrupt_reason_t interrupt_reason;
    int conn_error;
    bool conn_error_set;
#if FEATURE_EMBEDDED_SHELL
    bool embed;
    embed_process_t *embed_process;
#endif
    SS4S_AudioCapabilities audio_cap;
    SS4S_VideoCapabilities video_cap;
    SDL_cond *cond;
    SDL_mutex *mutex;
    SDL_Thread *thread;
    SS4S_Player *player;
};

void session_set_state(session_t *session, STREAMING_STATE state);

#define STREAM_VOLUME_LIST_MAX 640

/** This PC's stream volumes (backend/types.h stream_volume_t) as an Umbra host takes them: @p pc in percent or -1 for
 *  unchanged, and "name:level|..." . False for a host that cannot set them, and for the PC this runs on: its speakers
 *  are the ones being listened to. */
bool session_stream_volume(const SERVER_DATA *server, int *pc, char *programs, size_t size);

/** Fetches an Umbra host's own log into the kept support log, when one is being kept (session_worker.c). */
void session_log_host(GS_CLIENT client, const SERVER_DATA *server);

/** Why a stream stopped, in words, for the logs. */
const char *session_interrupt_reason_text(streaming_interrupt_reason_t reason);

#if FEATURE_EMBEDDED_SHELL
bool session_use_embedded(session_t *session);
#endif