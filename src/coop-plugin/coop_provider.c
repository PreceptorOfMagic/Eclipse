/*
 * ECLIPSE CO-OP AS A PLUGIN of Nonary's streaming SDK: a host-provider/1 and session-provider/1 pair.
 *
 * Two PCs, one picture. The session provider owns both connections, joins the two hosts' HEVC pictures into one
 * (session_video.c and the coop_* sources, linked in unchanged) and hands the viewer a single ordinary coded stream,
 * so any viewer with one HEVC decoder can show it. The second PC's connection stays in Eclipse's headless second
 * process, because moonlight-common-c keeps one session per process.
 *
 * THREADS (stream_provider.h): open and negotiate run on the caller's thread; start, pump, event and stop on the
 * session thread; close on either. moonlight-common-c and Eclipse keep their state in globals, so one session at a time.
 *
 * The request's "invocation" object names the pair. See README.md beside this file.
 */
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Limelight.h>
#include <SDL.h>

#include "app.h"
#include "app_launch.h"
#include "app_session.h"
#include "backend/aurora_host_caps.h"
#include "backend/pcmanager/priv.h"
#include "coop_json.h"
#include "coop_shim.h"
#include "errors.h"
#include "logging.h"
#include "stream/audio/coop_audio.h"
#include "stream/input/coop_input.h"
#include "stream/input/coop_pointer.h"
#include "stream/session.h"
#include "stream/session_priv.h"
#include "stream/video/coop_coord.h"
#include "stream/video/coop_session.h"
#include "stream/video/coop_tunables.h"
#include "stream/video/session_video.h"
#include "stream_provider.h"
#include "util/path.h"

#ifndef COOP_COORD_SOCKET
#define COOP_COORD_SOCKET "/tmp/aurora-coop.sock"
#endif

#define HOST_ID "core.host-provider.eclipse-coop"
#define SESSION_ID "core.session-provider.eclipse-coop"

/* One pane row must be a whole number of CTBs, or the host's padding lands at the seam (session.c). */
#define CTB 32
/* The longest pump may sleep. Returned rumble and the second PC's input link are polled, not signalled. */
#define PUMP_WAIT_US 4000u
/* The two PCs' sound is mixed in stereo (coop_audio.c). */
#define MIX_CHANNELS 2
/* How long both PCs may take to appear in one picture (COOP_FIRST_PICTURE_TIMEOUT_MS, streaming.controller.c). */
#define FIRST_PICTURE_TIMEOUT_MS 15000u

typedef struct {
    uuidstr_t uuid;
    char address[256];
    char app_name[COOP_APP_NAME_MAX];
    int port;
    int app_id;
    SERVER_DATA server;
    bool queried;
} pane_t;

typedef struct {
    bool present;
    uint8_t type;
    uint16_t caps;
} pad_t;

typedef struct {
    app_t app;
    bool settings_loaded;
    pane_t pane[2];
    int orientation;
    int pane_width, pane_height;
    uint16_t pad_mask;
    pad_t pads[APP_GAMEPAD_SLOTS];
    uint16_t active_mask;
    bool key_down[256], key_to_peer[256];
    bool quit;
    bool failed;
    uint32_t started_ms;
} coop_t;

/* The one session: everything below it is global state of Eclipse's own sources. */
static atomic_flag in_use = ATOMIC_FLAG_INIT;

static int32_t fail(const char *why) {
    commons_log_error("CoopPlugin", "%s", why);
    char quoted[384];
    if (coop_json_quote(why, quoted, sizeof(quoted))) {
        coop_shim_report("{\"kind\":\"error\",\"text\":%s}", quoted);
    }
    return -1;
}

/** negotiate has no stream to report to yet: its reply is the error message (src/app/plugins/README.md). */
static int32_t refuse(M7WriteV1 write, void *destination, const char *why) {
    commons_log_error("CoopPlugin", "%s", why);
    char quoted[384], reply[448];
    if (coop_json_quote(why, quoted, sizeof(quoted))) {
        const int n = snprintf(reply, sizeof(reply), "{\"kind\":\"error\",\"text\":%s}", quoted);
        write(destination, (const uint8_t *) reply, (size_t) n);
    }
    return -1;
}

/* ------------------------------------------------------------------------------------------ the pair ---- */

static bool uuid_valid(const char *text) {
    if (strlen(text) != UUIDSTR_LENGTH) {
        return false;
    }
    for (size_t i = 0; i < UUIDSTR_LENGTH; ++i) {
        if (strchr("0123456789abcdefABCDEF-", text[i]) == NULL) {
            return false;
        }
    }
    return true;
}

static bool read_pane(pane_t *pane, coop_json_t host) {
    char uuid[UUIDSTR_LENGTH + 1];
    if (!coop_json_str(coop_json_get(host, "uuid"), uuid, sizeof(uuid)) || !uuid_valid(uuid)) {
        return false;
    }
    uuidstr_fromstr(&pane->uuid, uuid);
    coop_json_str(coop_json_get(host, "address"), pane->address, sizeof(pane->address));
    if (!coop_json_str(coop_json_get(host, "app_name"), pane->app_name, sizeof(pane->app_name))) {
        SDL_strlcpy(pane->app_name, COOP_SESSION_APP_NAME, sizeof(pane->app_name));
    }
    pane->app_id = (int) coop_json_num(coop_json_get(host, "app_id"), 0);
    pane->port = (int) coop_json_num(coop_json_get(host, "http_port"), 0);
    return true;
}

/** The part of a request that can be judged without asking either PC. */
static const char *read_request(coop_t *coop, coop_json_t request) {
    const coop_json_t call = coop_json_get(request, "invocation");
    const coop_json_t hosts = coop_json_get(call, "hosts");
    if (hosts.at == NULL) {
        return "Co-op needs an invocation that names two computers";
    }
    for (int i = 0; i < 2; ++i) {
        if (!read_pane(&coop->pane[i], coop_json_at(hosts, (size_t) i))) {
            return "The co-op invocation does not name two computers";
        }
    }
    if (coop_json_at(hosts, 2).at != NULL || uuidstr_t_equals_t(&coop->pane[0].uuid, &coop->pane[1].uuid)) {
        return "Co-op takes two different computers";
    }
    char orientation[16];
    if (!coop_json_str(coop_json_get(call, "orientation"), orientation, sizeof(orientation))) {
        coop->orientation = -1;     /* the saved setting */
    } else if (strcmp(orientation, "horizontal") == 0) {
        coop->orientation = COOP_ORIENTATION_HORIZONTAL;
    } else if (strcmp(orientation, "vertical") == 0) {
        coop->orientation = COOP_ORIENTATION_VERTICAL;
    } else {
        return "The co-op orientation is horizontal or vertical";
    }
    return NULL;
}

static bool load_settings(coop_t *coop, coop_json_t call) {
    /* The application's own folder: the one holding the pairing keys it names (settings_initialize), or the one this
     * build of it would use. */
    char key_dir[1024];
    char *conf_dir = NULL;
    bool persistent = true;
    char *slash = coop_json_str(coop_json_get(call, "key_dir"), key_dir, sizeof(key_dir)) ? strrchr(key_dir, '/')
                                                                                         : NULL;
    if (slash != NULL && slash != key_dir && strcmp(slash, "/key") == 0) {
        *slash = '\0';
        conf_dir = strdup(key_dir);
    } else {
        conf_dir = path_pref(&persistent);
    }
    if (conf_dir == NULL) {
        return false;
    }
    settings_initialize(&coop->app.settings, conf_dir);
    coop->settings_loaded = true;
    /* READ ONLY. The application owns moonlight.ini and hosts.ini; this copy must never write either. */
    settings_read(&coop->app.settings);
    coop->app.settings.settings_save_allowed = false;
    /* The TV's raw mouse devices are the application's to open. */
    coop->app.settings.hardware_mouse = false;
    return true;
}

static void apply_request(coop_t *coop, coop_json_t request) {
    app_settings_t *settings = &coop->app.settings;
    char text[64];
    int width = 0, height = 0, fps = 0;
    char tail = '\0';
    /* "1920x1080x60" from the SDK's own player, an object from Eclipse. */
    const coop_json_t mode = coop_json_get(request, "mode");
    bool given = coop_json_str(mode, text, sizeof(text))
                 ? sscanf(text, "%dx%dx%d%c", &width, &height, &fps, &tail) == 3 : false;
    if (!given) {
        width = (int) coop_json_num(coop_json_get(mode, "width"), 0);
        height = (int) coop_json_num(coop_json_get(mode, "height"), 0);
        fps = (int) coop_json_num(coop_json_get(mode, "fps"), 0);
    }
    if (width >= 256 && width <= 8192 && height >= 256 && height <= 8192 && fps >= 10 && fps <= 1000) {
        settings->stream.width = width;
        settings->stream.height = height;
        if (fps != settings->stream.fps) {
            settings->stream.fps = fps;
            settings->stream.clientRefreshRateX100 = 0;
        }
    }
    const double kbps = coop_json_num(coop_json_get(request, "bitrate_kbps"), 0);
    if (kbps >= 500 && kbps <= 1000000) {
        settings->stream.bitrate = (int) kbps;
        settings->stream_bitrate_defaulted = false;     /* or settings_refresh_auto_bitrate() replaces it */
    }
    const coop_json_t call = coop_json_get(request, "invocation");
    /* hdr:false turns it off for this session; true cannot turn on what the user switched off. */
    settings->hdr = settings->hdr && coop_json_bool(coop_json_get(call, "hdr"), true);
    char profile[32];
    if (coop_json_str(coop_json_get(request, "profile"), profile, sizeof(profile)) && strcmp(profile, "hevc") == 0) {
        settings->hdr = false;
    }

    /* Each host's "pads" lists the controller slots that drive it. Without either list the saved assignment stands. */
    const coop_json_t hosts = coop_json_get(call, "hosts");
    uint16_t wants[2] = {0, 0};
    bool assigned = false;
    for (int h = 0; h < 2; ++h) {
        const coop_json_t pads = coop_json_get(coop_json_at(hosts, (size_t) h), "pads");
        assigned = assigned || !coop_json_null(pads);
        for (size_t i = 0; i < APP_GAMEPAD_SLOTS; ++i) {
            const int slot = (int) coop_json_num(coop_json_at(pads, i), -1);
            if (slot >= 0 && slot < APP_GAMEPAD_SLOTS) {
                wants[h] |= (uint16_t) (1u << slot);
            }
        }
    }
    for (int slot = 0; assigned && slot < APP_GAMEPAD_SLOTS; ++slot) {
        const bool first = (wants[0] >> slot) & 1, second = (wants[1] >> slot) & 1;
        settings->coop_pad_pane[slot] = first && second ? COOP_PAD_BOTH
                                                        : second ? COOP_PAD_SECONDARY : COOP_PAD_PRIMARY;
    }
    coop->pad_mask = wants[0] | wants[1];
    coop_shim_keep_logs(coop_json_bool(coop_json_get(call, "keep_logs"), false));
}

/** Ask a PC what it is and check the application. NULL, or why it cannot take part. */
static const char *query_pane(coop_t *coop, pane_t *pane) {
    static char why[256];
    pclist_t *node = (pclist_t *) pcmanager_node(pcmanager, &pane->uuid);
    if (node == NULL || node->server == NULL) {
        return "A co-op computer is not in this device's list of computers";
    }
    const char *address = pane->address[0] != '\0' ? pane->address : node->server->serverInfo.address;
    const uint16_t port = pane->port > 0 && pane->port <= UINT16_MAX ? (uint16_t) pane->port
                          : node->server->extPort ? node->server->extPort : 47989;
    GS_CLIENT client = gs_new(coop->app.settings.key_dir);
    if (client == NULL) {
        return "This device's pairing keys could not be read";
    }
    const char *result = NULL;
    /* unsupported=true, as the second process does: hosts with a virtual display advertise no matching mode. */
    if (gs_get_status(client, &pane->server, strdup(address), port, true) != GS_OK) {
        snprintf(why, sizeof(why), "%s did not answer", address);
        result = why;
        goto done;
    }
    pane->queried = true;
    const char *name = pane->server.hostname != NULL ? pane->server.hostname : address;
    if (pane->server.uuid == NULL || !uuidstr_t_equals_s(&pane->uuid, pane->server.uuid)) {
        snprintf(why, sizeof(why), "The computer at %s is not the one chosen for co-op", address);
        result = why;
        goto done;
    }
    if (!pane->server.paired) {
        snprintf(why, sizeof(why), "%s is not paired with this device", name);
        result = why;
        goto done;
    }
    PAPP_LIST apps = NULL;
    int found = 0;
    if (gs_applist(client, &pane->server, &apps) == GS_OK) {
        for (const APP_LIST *app = apps; app != NULL; app = app->next) {
            if (app->id <= 0 || app->name == NULL || strcmp(app->name, pane->app_name) != 0) {
                continue;
            }
            if (found == 0 || app->id == pane->app_id) {
                found = app->id;
            }
        }
    }
    while (apps != NULL) {
        PAPP_LIST next = apps->next;
        free(apps->name);
        free(apps);
        apps = next;
    }
    if (found == 0) {
        snprintf(why, sizeof(why), "%s does not offer %s", name, pane->app_name);
        result = why;
        goto done;
    }
    pane->app_id = found;
    /* The codec plan and the quit request read the list's copy (coop_session_plan_for_pair, session_worker.c). */
    serverdata_free(node->server);
    node->server = serverdata_clone(&pane->server);
done:
    gs_destroy(client);
    return result;
}

static void free_server(pane_t *pane) {
    if (!pane->queried) {
        return;
    }
    /* serverdata_free() also frees the struct, which is embedded here: give it a heap copy that owns the strings. */
    PSERVER_DATA owned = serverdata_new();
    *owned = pane->server;
    serverdata_free(owned);
    pane->queried = false;
}

static bool stays_inside(const pane_t *pane) {
    return pane->server.umbraCapsKnown && (pane->server.umbraCaps & UMBRA_CAP_COOP_PANE) != 0;
}

/** What start_stream() in ui/launcher/coop.dialog.c publishes for this process and the second one. */
static void publish_session(coop_t *coop) {
    const coop_stream_plan_t plan = coop_session_plan_for_pair(&coop->pane[0].uuid, &coop->pane[1].uuid,
                                                               &coop->pane[0].server);
    coop_session_t session;
    memset(&session, 0, sizeof(session));
    SDL_strlcpy(session.primary_uuid, coop->pane[0].uuid.data, sizeof(session.primary_uuid));
    SDL_strlcpy(session.secondary_uuid, coop->pane[1].uuid.data, sizeof(session.secondary_uuid));
    session.primary_app_id = coop->pane[0].app_id;
    session.secondary_app_id = coop->pane[1].app_id;
    if (!coop_app_is_pane(coop->pane[0].app_name)) {
        SDL_strlcpy(session.primary_app, coop->pane[0].app_name, sizeof(session.primary_app));
    }
    if (!coop_app_is_pane(coop->pane[1].app_name)) {
        SDL_strlcpy(session.secondary_app, coop->pane[1].app_name, sizeof(session.secondary_app));
    }
    if (coop->orientation < 0) {
        coop->orientation = coop->app.settings.coop_orientation;
    }
    coop->orientation = coop_orientation_for_mode(coop->orientation, plan.mode);
    session.orientation = coop->orientation;
    session.stream_mode = (int) plan.mode;
    session.gpu_hevc = plan.gpu_hevc;
    /* The second process reads the saved settings: what this request changed has to be handed to it. */
    const app_settings_t *settings = &coop->app.settings;
    const bool hdr_allowed = plan.hdr_allowed && settings->hdr;
    session.hdr_allowed = hdr_allowed ? 1 : 2;
    coop_stream_mode_publish(plan.mode, hdr_allowed);
    char number[16];
    snprintf(number, sizeof(number), "%d", settings->stream.fps);
    setenv("COOP_STREAM_FPS", number, 1);
    snprintf(number, sizeof(number), "%d", settings->stream.bitrate);
    setenv("COOP_STREAM_KBPS", number, 1);
    coop_session_set(&session);
    app_launch_set_coop_requested(true);
    app_launch_keep_host_monitors_on();
    /* An Umbra host keeps its encoder inside its own half when asked. Any other one has to be joined without its help. */
    const bool both_tuned = coop->app.settings.coop_host_tuning && stays_inside(&coop->pane[0]) &&
                            stays_inside(&coop->pane[1]);
    coop_exact_join_want((!both_tuned || access("/tmp/coop-exact-on", F_OK) == 0) &&
                         access("/tmp/coop-exact-off", F_OK) != 0);
    /* COOP_PIN_WOKEN and COOP_PIN_AUTOENTRY are left as they are: the application decided them and they reach the
     * second process through the environment, as without a plugin. */
}

/** The pane each host is asked for: session_config_init()'s arithmetic, checked against it in start(). */
static void pane_geometry(coop_t *coop, int *fps) {
    int width = coop->app.settings.stream.width, height = coop->app.settings.stream.height;
    const int height_override = coop_tunables_height();
    if (height_override > 0 && height > 0) {
        width = width * height_override / height;
        height = height_override;
    }
    if (coop->orientation == COOP_ORIENTATION_VERTICAL) {
        coop->pane_width = width / 2;
        coop->pane_height = coop_gpu_hevc_resolved() ? (height + CTB - 1) & ~(CTB - 1) : height;
    } else {
        coop->pane_width = width;
        coop->pane_height = (height / 2 + CTB - 1) / CTB * CTB;
    }
    const int fps_override = coop_tunables_fps();
    *fps = fps_override > 0 ? fps_override : coop->app.settings.stream.fps;
}

/* ------------------------------------------------------------------------------------------ session ---- */

static void *session_open(const M7OpenV1 *info) {
    (void) info;
    if (atomic_flag_test_and_set(&in_use)) {
        commons_log_error("CoopPlugin", "a co-op session is already open");
        return NULL;
    }
    coop_t *coop = calloc(1, sizeof(*coop));
    if (coop == NULL) {
        atomic_flag_clear(&in_use);
        return NULL;
    }
    commons_logging_init("eclipse-coop");
    return coop;
}

static int32_t session_negotiate(void *context, const uint8_t *request, size_t request_bytes, const uint8_t *handoff,
                                 size_t handoff_bytes, M7WriteV1 write, void *destination) {
    coop_t *coop = context;
    /* The host provider's handoff is the request it checked; anything else did not come from it. */
    if (handoff_bytes != request_bytes || memcmp(request, handoff, request_bytes) != 0) {
        return refuse(write, destination, "The co-op request was not authorized");
    }
    const coop_json_t root = coop_json_parse(request, request_bytes);
    const char *why = read_request(coop, root);
    if (why != NULL) {
        return refuse(write, destination, why);
    }
    app_t *app = &coop->app;
    if (!load_settings(coop, coop_json_get(root, "invocation"))) {
        return refuse(write, destination, "The settings folder could not be opened");
    }
    app_configuration = &app->settings;
    global = app;
    app->running = true;
    app->main_thread_id = SDL_ThreadID();
    apply_request(coop, root);
    if ((app->settings.stream.width <= 0) || (app->settings.stream.height <= 0)) {
        return refuse(write, destination, "The stream size is not known");
    }
    app->ui.width = app->settings.stream.width;
    app->ui.height = app->settings.stream.height;
    /* The viewer decodes. Co-op is HEVC only; HDR was settled from the settings and the request. */
    app->ss4s.video_cap = (SS4S_VideoCapabilities) {
            .codecs = SS4S_VIDEO_H265,
            .hdr = true,
            .fullColorRange = false,
            .colorSpace = SS4S_VIDEO_CAP_COLORSPACE_BT2020 | SS4S_VIDEO_CAP_COLORSPACE_BT709,
    };
    app->ss4s.audio_cap = (SS4S_AudioCapabilities) {.codecs = SS4S_AUDIO_PCM_S16LE, .maxChannels = 2};
    settings_refresh_auto_bitrate(&app->settings, &app->ss4s.video_cap);

    coop_shim_reset(app, coop->pad_mask);
    pcmanager = pcmanager_new(app, NULL);
    pcmanager->known_hosts_save_allowed = false;
    for (int i = 0; i < 2; ++i) {
        if ((why = query_pane(coop, &coop->pane[i])) != NULL) {
            return refuse(write, destination, why);
        }
    }
    publish_session(coop);
    int fps = 0;
    pane_geometry(coop, &fps);
    const bool vertical = coop->orientation == COOP_ORIENTATION_VERTICAL;
    const bool hdr = app->settings.hdr && coop_hdr_allowed_resolved();
    char media[256];
    const int n = snprintf(media, sizeof(media),
                           "{\"video\":{\"width\":%d,\"height\":%d,\"fps\":%d,\"profile\":\"%s\"},"
                           "\"audio\":{\"rate\":48000,\"channels\":%d},\"contacts\":false}",
                           coop->pane_width * (vertical ? 2 : 1), coop->pane_height * (vertical ? 1 : 2), fps,
                           hdr ? "hevc10-hdr" : "hevc", MIX_CHANNELS);
    return write(destination, (const uint8_t *) media, (size_t) n);
}

static STREAMING_STATE session_state(session_t *session) {
    SDL_LockMutex(session->mutex);
    const STREAMING_STATE state = session->state;
    SDL_UnlockMutex(session->mutex);
    return state;
}

/** Join Eclipse's session, however far it got. Both hosts are left paused unless a quit was asked for. */
static void end_session(coop_t *coop) {
    if (coop->app.session != NULL) {
        session_interrupt(coop->app.session, coop->quit, STREAMING_INTERRUPT_USER);
        app_session_destroy(&coop->app);
    }
    coop_tunables_disarm();
}

static int32_t session_start(void *context, const M7StreamIoV1 *io) {
    coop_t *coop = context;
    if (io == NULL || io->version != 1 || io->size < offsetof(M7StreamIoV1, video_frame)) {
        return -1;
    }
    coop_tunables_arm(coop->orientation);
    coop_pointer_set_local_pane(-1);
    coop_audio_prepare_local_host(false);
    coop_pointer_set_pins(-1, -1);
    coop_coord_reap_orphan_secondaries(COOP_COORD_SOCKET);

    pane_t *mine = &coop->pane[0];
    APP_LIST entry = {.name = mine->app_name, .id = mine->app_id, .hdr = 0, .next = NULL};
    session_t *session = session_create(&coop->app, app_configuration, &mine->server, &entry);
    if (session == NULL) {
        end_session(coop);
        return fail(streaming_errmsg[0] != '\0' ? streaming_errmsg : "The co-op session could not be created");
    }
    coop->app.session = session;
    if (session->config.stream.width != coop->pane_width || session->config.stream.height != coop->pane_height) {
        commons_log_error("CoopPlugin", "pane is %dx%d, promised %dx%d", session->config.stream.width,
                          session->config.stream.height, coop->pane_width, coop->pane_height);
        end_session(coop);
        return fail("The co-op picture size changed while starting");
    }
    for (;;) {
        coop_shim_drain(io, PUMP_WAIT_US);
        /* A session that failed has already ended itself through the bus (app_session_destroy). */
        const STREAMING_STATE state = coop->app.session != NULL ? session_state(coop->app.session) : STREAMING_ERROR;
        if (state == STREAMING_STREAMING) {
            coop->started_ms = SDL_GetTicks();
            return 0;
        }
        const bool stopped = io->stopped(io->context) != 0;
        if (state == STREAMING_ERROR || stopped) {
            LiInterruptConnection();
            end_session(coop);
            fail(stopped ? "Stopped while starting"
                         : streaming_errmsg[0] != '\0' ? streaming_errmsg : "The co-op session could not start");
            coop_shim_drain(io, 0);
            return -1;
        }
    }
}

static int32_t session_pump(void *context, const M7StreamIoV1 *io, uint64_t wait_us) {
    coop_t *coop = context;
    coop_input_coord_pump();
    const bool more = coop_shim_drain(io, wait_us < PUMP_WAIT_US ? wait_us : PUMP_WAIT_US);
    if (coop->app.session == NULL) {
        if (streaming_errno == GS_OK) {
            return 1;
        }
        if (!coop->failed) {
            coop->failed = true;
            fail(streaming_errmsg);
            coop_shim_drain(io, 0);
        }
        return -1;
    }
    const bool incompatible = coop_pictures_incompatible();
    if (!coop->failed && !coop_shim_joined() &&
        (incompatible || SDL_GetTicks() - coop->started_ms >= FIRST_PICTURE_TIMEOUT_MS)) {
        coop->failed = true;
        fail(incompatible ? "Could not start co-op: the graphics cards in these two PCs encode video differently, so "
                            "the two halves cannot be joined"
                          : "Could not start co-op: both PCs connected, but their pictures could not be joined");
        coop_shim_drain(io, 0);
    }
    return coop->failed ? -1 : more ? 2 : 0;
}

static void session_stop(void *context, const M7StreamIoV1 *io) {
    (void) io;
    end_session(context);
}

static void session_reset(void *context) {
    (void) context;
}

static void session_close(void *context) {
    coop_t *coop = context;
    end_session(coop);
    coop_session_clear();
    unsetenv("COOP_STREAM_FPS");
    unsetenv("COOP_STREAM_KBPS");
    app_launch_set_coop_requested(false);
    if (pcmanager != NULL) {
        /* close may run on another thread than negotiate; nothing else uses the list any more. */
        pcmanager->thread_id = SDL_ThreadID();
        pcmanager_destroy(pcmanager);
        pcmanager = NULL;
    }
    free_server(&coop->pane[0]);
    free_server(&coop->pane[1]);
    coop_shim_release();
    if (coop->settings_loaded) {
        settings_clear(&coop->app.settings);
    }
    app_configuration = NULL;
    global = NULL;
    free(coop);
    commons_logging_deinit();
    atomic_flag_clear(&in_use);
}

/* -------------------------------------------------------------------------------------------- input ---- */

static int number(coop_json_t event, const char *key, int fallback) {
    const double value = coop_json_num(coop_json_get(event, key), fallback);
    return value >= -2147483648.0 && value <= 2147483647.0 ? (int) value : fallback;
}

static void send_key(coop_t *coop, int code, bool down, int modifiers) {
    if (code <= 0 || code > 255) {
        return;
    }
    /* A key goes up on the PC it went down on, even when the pointer has crossed since. */
    const bool peer = down && !coop->key_down[code] ? coop_pointer_keys_to_peer() : coop->key_to_peer[code];
    coop->key_down[code] = down;
    coop->key_to_peer[code] = peer;
    const short key = (short) (0x8000 | code);
    const char action = down ? KEY_ACTION_DOWN : KEY_ACTION_UP;
    if (peer) {
        coop_input_send_keyboard(key, action, (char) modifiers);
    } else {
        LiSendKeyboardEvent(key, action, (char) modifiers);
    }
}

static uint8_t pad_type(int family) {
    /* M7ControllerV1: 0 unknown, 1 Xbox, 2 PlayStation, 3 Nintendo, 4 Steam. The first four are GameStream's. */
    return family >= LI_CTYPE_XBOX && family <= LI_CTYPE_NINTENDO ? (uint8_t) family : LI_CTYPE_UNKNOWN;
}

static uint16_t pad_caps(int family) {
    return LI_CCAP_RUMBLE | (family == LI_CTYPE_NINTENDO ? 0 : LI_CCAP_ANALOG_TRIGGERS);
}

static void pad_arrive(coop_t *coop, int slot) {
    const pad_t *pad = &coop->pads[slot];
    const int primary = coop_input_primary_slot(slot);
    if (primary >= 0) {
        LiSendControllerArrivalEvent((uint8_t) primary, coop_input_primary_mask(coop->active_mask), pad->type,
                                     0xFFFFFFFF, pad->caps);
    }
    coop_input_send_arrive(slot, coop->active_mask, pad->type, pad->caps, 0xFFFFFFFF);
}

static void pad_describe(coop_t *coop, int slot, int family, int caps) {
    pad_t *pad = &coop->pads[slot];
    const pad_t next = {pad->present, pad_type(family), caps >= 0 ? (uint16_t) caps : pad_caps(family)};
    const bool changed = next.type != pad->type || next.caps != pad->caps;
    *pad = next;
    if (changed && pad->present) {
        pad_arrive(coop, slot);
    }
}

static void pad_state(coop_t *coop, int slot, bool active, coop_json_t state) {
    pad_t *pad = &coop->pads[slot];
    const int primary = coop_input_primary_slot(slot);
    if (!active) {
        if (!pad->present) {
            return;
        }
        pad->present = false;
        coop->active_mask &= (uint16_t) ~(1u << slot);
        if (primary >= 0) {
            LiSendMultiControllerEvent((short) primary, (short) coop_input_primary_mask(coop->active_mask), 0, 0, 0, 0,
                                       0, 0, 0);
        }
        coop_input_send_remove(slot, coop->active_mask);
        return;
    }
    if (!pad->present) {
        pad->present = true;
        coop->active_mask |= (uint16_t) (1u << slot);
        if (pad->caps == 0) {
            pad->caps = pad_caps(pad->type);
        }
        pad_arrive(coop, slot);
    }
    const double buttons = coop_json_num(coop_json_get(state, "buttons"), 0);
    const int flags = buttons >= 0 && buttons <= 4294967295.0 ? (int) (uint32_t) buttons : 0;
    const unsigned char lt = (unsigned char) number(state, "lt", 0), rt = (unsigned char) number(state, "rt", 0);
    const short lx = (short) number(state, "lx", 0), ly = (short) number(state, "ly", 0);
    const short rx = (short) number(state, "rx", 0), ry = (short) number(state, "ry", 0);
    if (primary >= 0) {
        LiSendMultiControllerEvent((short) primary, (short) coop_input_primary_mask(coop->active_mask), flags, lt, rt,
                                   lx, ly, rx, ry);
    }
    coop_input_send_controller(slot, coop->active_mask, (short) flags, lt, rt, lx, ly, rx, ry);
}

/** The slot an event is about: the focused controller, or "pad" where an application says which. */
static int event_pad(coop_json_t event) {
    const int slot = number(event, "pad", 0);
    return slot >= 0 && slot < APP_GAMEPAD_SLOTS ? slot : -1;
}

static void send_motion(coop_t *coop, coop_json_t event) {
    const int slot = event_pad(event), sensor = number(event, "sensor", 0);
    const coop_json_t value = coop_json_get(event, "value");
    if (slot < 0 || (sensor != LI_MOTION_TYPE_ACCEL && sensor != LI_MOTION_TYPE_GYRO)) {
        return;
    }
    const float x = (float) coop_json_num(coop_json_at(value, 0), 0);
    const float y = (float) coop_json_num(coop_json_at(value, 1), 0);
    const float z = (float) coop_json_num(coop_json_at(value, 2), 0);
    const int primary = coop_input_primary_slot(slot);
    if (primary >= 0) {
        LiSendControllerMotionEvent((uint8_t) primary, (uint8_t) sensor, x, y, z);
    }
    coop_input_send_sensor(slot, coop->active_mask, (uint8_t) sensor, SDL_GetTicks(), x, y, z);
}

static void send_pad_touch(coop_t *coop, coop_json_t event) {
    char phase[8];
    const int slot = event_pad(event);
    if (slot < 0 || number(event, "surface", 0) != 0 ||
        !coop_json_str(coop_json_get(event, "phase"), phase, sizeof(phase))) {
        return;
    }
    const uint8_t type = strcmp(phase, "down") == 0 ? LI_TOUCH_EVENT_DOWN
                                                   : strcmp(phase, "up") == 0 ? LI_TOUCH_EVENT_UP : LI_TOUCH_EVENT_MOVE;
    const uint32_t finger = (uint32_t) number(event, "finger", 0);
    const float x = (float) coop_json_num(coop_json_get(event, "x"), 0);
    const float y = (float) coop_json_num(coop_json_get(event, "y"), 0);
    const float pressure = (float) coop_json_num(coop_json_get(event, "pressure"), 0);
    const int primary = coop_input_primary_slot(slot);
    if (primary >= 0) {
        LiSendControllerTouchEvent((uint8_t) primary, type, finger, x, y, pressure);
    }
    coop_input_send_touchpad(slot, coop->active_mask, type, finger, x, y, pressure);
}

static int32_t session_event(void *context, const M7StreamIoV1 *io, const uint8_t *json, size_t bytes) {
    (void) io;
    coop_t *coop = context;
    const coop_json_t event = coop_json_parse(json, bytes);
    char kind[24];
    if (!coop_json_str(coop_json_get(event, "kind"), kind, sizeof(kind)) || coop->app.session == NULL) {
        return 0;
    }
    if (strcmp(kind, "refresh") == 0) {
        coop_shim_need_keyframe();
        return 0;
    }
    if (strcmp(kind, "quit") == 0) {
        /* Eclipse's Quit, as opposed to Disconnect: the stop that follows ends the application on both PCs. */
        coop->quit = true;
        return 0;
    }
    if (coop->app.settings.viewonly) {
        return 0;
    }
    if (strcmp(kind, "pad") == 0) {
        const int slot = event_pad(event);
        if (slot >= 0) {
            pad_state(coop, slot, coop_json_bool(coop_json_get(event, "active"), false), coop_json_get(event, "state"));
        }
    } else if (strcmp(kind, "additional") == 0) {
        const coop_json_t pads = coop_json_get(event, "pads");
        for (int slot = 1; slot < APP_GAMEPAD_SLOTS; ++slot) {
            const coop_json_t pad = coop_json_at(pads, (size_t) slot - 1);
            if (!coop_json_null(pad)) {
                pad_describe(coop, slot, number(pad, "family", 0), number(pad, "capabilities", -1));
            }
            pad_state(coop, slot, !coop_json_null(pad), coop_json_get(pad, "state"));
        }
    } else if (strcmp(kind, "controller") == 0) {
        const int slot = event_pad(event);
        int caps = number(event, "capabilities", -1);
        if (caps >= 0 && coop_json_bool(coop_json_get(event, "touchpad"), false)) {
            caps |= LI_CCAP_TOUCHPAD;
        }
        if (slot >= 0) {
            pad_describe(coop, slot, number(event, "family", 0), caps);
        }
    } else if (strcmp(kind, "motion") == 0) {
        send_motion(coop, event);
    } else if (strcmp(kind, "pad_touch") == 0) {
        send_pad_touch(coop, event);
    } else if (strcmp(kind, "battery") == 0) {
        const int slot = event_pad(event), primary = slot >= 0 ? coop_input_primary_slot(slot) : -1;
        if (primary >= 0) {
            LiSendControllerBatteryEvent((uint8_t) primary, (uint8_t) number(event, "state", LI_BATTERY_STATE_UNKNOWN),
                                         (uint8_t) number(event, "percent", LI_BATTERY_PERCENTAGE_UNKNOWN));
        }
    } else if (strcmp(kind, "position") == 0) {
        coop_pointer_position(number(event, "x", 0), number(event, "y", 0), number(event, "width", 0),
                              number(event, "height", 0));
    } else if (strcmp(kind, "move") == 0) {
        LiSendMouseMoveEvent((short) number(event, "x", 0), (short) number(event, "y", 0));
    } else if (strcmp(kind, "button") == 0) {
        coop_pointer_button(coop_json_bool(coop_json_get(event, "down"), false) ? BUTTON_ACTION_PRESS
                                                                               : BUTTON_ACTION_RELEASE,
                            number(event, "button", 0));
    } else if (strcmp(kind, "scroll") == 0) {
        /* "fine" is Eclipse's: 1/120 of a click, where the SDK counts whole ones. */
        const coop_json_t fine = coop_json_get(event, "fine");
        if (coop_json_null(fine)) {
            coop_pointer_scroll(number(event, "y", 0), number(event, "x", 0));
        } else {
            coop_pointer_scroll_high_res((int) coop_json_num(coop_json_at(fine, 1), 0));
            coop_pointer_scroll(0, number(event, "x", 0));
        }
    } else if (strcmp(kind, "key") == 0) {
        send_key(coop, number(event, "code", 0), coop_json_bool(coop_json_get(event, "down"), false),
                 number(event, "modifiers", 0));
    } else if (strcmp(kind, "text") == 0) {
        char text[256];
        if (coop_json_str(coop_json_get(event, "text"), text, sizeof(text)) && text[0] != '\0') {
            LiSendUtf8TextEvent(text, (unsigned int) strlen(text));
        }
    }
    return 0;
}

/* session_input.c and its SDL handlers belong to the application; these are the ends session.c and session_video.c
 * hold on to. */

void session_input_init(stream_input_t *input, session_t *session, app_input_t *app_input,
                        const session_config_t *settings) {
    input->session = session;
    input->input = app_input;
    input->view_only = settings->view_only;
}

void session_input_deinit(stream_input_t *input) { (void) input; }

void session_input_interrupt(stream_input_t *input) { input->started = false; }

void session_input_started(stream_input_t *input) { input->started = true; }

void session_input_stopped(stream_input_t *input) { input->started = false; }

void session_input_screen_keyboard_opened(stream_input_t *input) { (void) input; }

void session_input_screen_keyboard_closed(stream_input_t *input) { (void) input; }

/** Android's Home button goes to the application's own session, which reports it as a pad's button. */
void stream_input_send_guide(stream_input_t *input) { (void) input; }

/** The second PC's session came up after its controllers were announced; tell it again (session_gamepad.c). */
void stream_input_reannounce_peer_gamepads(stream_input_t *input) {
    (void) input;
    coop_t *coop = (coop_t *) global;      /* app is the first member; runs on the session thread */
    for (int slot = 0; coop != NULL && slot < APP_GAMEPAD_SLOTS; ++slot) {
        const pad_t *pad = &coop->pads[slot];
        if (pad->present) {
            coop_input_send_arrive(slot, coop->active_mask, pad->type, pad->caps, 0xFFFFFFFF);
        }
    }
}

/* --------------------------------------------------------------------------------------------- host ---- */

static char host_token;

static void *host_open(const M7OpenV1 *info) {
    (void) info;
    return &host_token;
}

static void host_close(void *context) { (void) context; }

/* Discovery, pairing and the library stay with the application, which already has them. This side only decides whether a
 * request may start a co-op session; the PCs themselves are asked in negotiate, where the answers are kept. */
static int32_t host_call(void *context, const char *operation, const uint8_t *args, size_t length, M7WriteV1 write,
                         void *destination) {
    (void) context;
    if (strcmp(operation, "authorize") != 0) {
        commons_log_warn("CoopPlugin", "host operation %s is the application's", operation);
        return -1;
    }
    coop_t *probe = calloc(1, sizeof(*probe));
    if (probe == NULL) {
        return -1;
    }
    const char *why = read_request(probe, coop_json_parse(args, length));
    free(probe);
    if (why != NULL) {
        commons_log_error("CoopPlugin", "%s", why);
        return -1;
    }
    return write(destination, args, length);
}

/* ------------------------------------------------------------------------------------------- tables ---- */

static const M7HostProviderV1 host_table = {
        .base = {.version = M7_MEDIA_ABI, .size = sizeof(M7HostProviderV1), .id = HOST_ID,
                 .contract = "host-provider/1", .open = host_open, .close = host_close},
        .call = host_call,
};

static const M7SessionProviderV1 session_table = {
        .base = {.version = M7_MEDIA_ABI, .size = sizeof(M7SessionProviderV1), .id = SESSION_ID,
                 .contract = "session-provider/1", .open = session_open, .close = session_close,
                 .reset = session_reset},
        .negotiate = session_negotiate,
        .start = session_start,
        .pump = session_pump,
        .event = session_event,
        .stop = session_stop,
};

M7_MEDIA_EXPORT const M7MediaV1 *m7_get_provider_v1(const char *contract);

M7_MEDIA_EXPORT const M7MediaV1 *m7_get_provider_v1(const char *contract) {
    if (strcmp(contract, "host-provider/1") == 0) {
        return &host_table.base;
    }
    return strcmp(contract, "session-provider/1") == 0 ? &session_table.base : NULL;
}
