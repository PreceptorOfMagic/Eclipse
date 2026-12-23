#include "volume.dialog.h"

#include "app.h"
#include "backend/aurora_host_caps.h"
#include "backend/pcmanager.h"
#include "backend/types.h"
#include "client.h"
#include "errors.h"
#include "executor.h"
#include "logging.h"
#include "lvgl/theme/lv_theme_moonlight.h"
#include "lvgl/util/lv_app_utils.h"
#include "ui/ui_hover.h"
#include "util/bus.h"
#include "util/i18n.h"

#include <SDL.h>
#include <stdlib.h>
#include <string.h>

#define VOLUME_STEP 5
/** The PC's own row plus the programs: those with a stored level, then the others the PC names. */
#define ROWS_MAX 33

typedef struct volume_dialog_t volume_dialog_t;

/** The program list being fetched. It outlives a dialog closed meanwhile, which then only clears dlg (UI thread). */
typedef struct volume_fetch_t {
    volume_dialog_t *dlg;
    app_t *app;
    uuidstr_t uuid;
    char *text;
    int result;
} volume_fetch_t;

typedef struct volume_row_t {
    volume_dialog_t *dlg;
    char program[STREAM_VOLUME_NAME_MAX];      /* "" = the PC itself */
    lv_obj_t *value;
} volume_row_t;

struct volume_dialog_t {
    lv_obj_t *msgbox;
    lv_obj_t *note;
    uuidstr_t uuid;
    volume_row_t rows[ROWS_MAX];
    int row_count;
    volume_fetch_t *fetch;
    void (*on_closed)(void *);
    void *userdata;
};

void volume_summary(const uuidstr_t *uuid, char *out, size_t out_size) {
    const pclist_t *node = pcmanager_node(pcmanager, uuid);
    const int pc = node != NULL ? stream_volume_get(&node->volume, "") : -1;
    const int programs = node != NULL ? node->volume.program_count : 0;
    char count[48] = "";
    if (programs > 0) {
        SDL_snprintf(count, sizeof(count), programs == 1 ? locstr("%d program") : locstr("%d programs"), programs);
    }
    if (pc >= 0) {
        SDL_snprintf(out, out_size, "%s %d%%%s%s", locstr("PC"), pc, programs > 0 ? ", " : "", count);
    } else {
        SDL_strlcpy(out, programs > 0 ? count : locstr("Not changed"), out_size);
    }
}

static int row_level(const volume_row_t *row) {
    const pclist_t *node = pcmanager_node(pcmanager, &row->dlg->uuid);
    return node != NULL ? stream_volume_get(&node->volume, row->program) : -1;
}

static void row_refresh(volume_row_t *row) {
    const int level = row_level(row);
    if (level < 0) {
        lv_label_set_text(row->value, locstr("Not changed"));
    } else {
        lv_label_set_text_fmt(row->value, "%d%%", level);
    }
    lv_obj_set_style_text_opa(row->value, level < 0 ? LV_OPA_50 : LV_OPA_COVER, 0);
}

static void row_set(volume_row_t *row, int level) {
    pcmanager_set_host_volume(pcmanager, &row->dlg->uuid, row->program, level);
    row_refresh(row);
}

/** One step from the stored level; the first press starts at 100. */
static void row_step(volume_row_t *row, int direction) {
    const int level = row_level(row);
    row_set(row, level < 0 ? 100 : LV_CLAMP(0, level + direction * VOLUME_STEP, 100));
}

static void row_key_cb(lv_event_t *e) {
    volume_row_t *row = lv_event_get_user_data(e);
    lv_group_t *group = lv_obj_get_group(lv_event_get_current_target(e));
    switch (lv_event_get_key(e)) {
        case LV_KEY_LEFT:
            row_step(row, -1);
            break;
        case LV_KEY_RIGHT:
            row_step(row, 1);
            break;
        case LV_KEY_UP:
            lv_group_focus_prev(group);
            break;
        case LV_KEY_DOWN:
            lv_group_focus_next(group);
            break;
        default:
            break;
    }
}

/** OK, or a click on the row beside its buttons: leave this level alone, or set one. */
static void row_click_cb(lv_event_t *e) {
    volume_row_t *row = lv_event_get_user_data(e);
    row_set(row, row_level(row) < 0 ? 100 : -1);
}

static void minus_cb(lv_event_t *e) {
    row_step(lv_event_get_user_data(e), -1);
}

static void plus_cb(lv_event_t *e) {
    row_step(lv_event_get_user_data(e), 1);
}

static void cancel_cb(lv_event_t *e) {
    volume_dialog_t *dlg = lv_event_get_user_data(e);
    lv_msgbox_close_async(dlg->msgbox);
}

/** "-" and "+" for a pointer. Plain objects on purpose: a button would join the focus group, and with a remote
 *  the row itself takes left and right. */
static void step_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, volume_row_t *row) {
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, lv_dpx(36), lv_dpx(30));
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(obj, lv_dpx(4), 0);
    ui_hover_mark(obj);
    lv_obj_add_event_cb(obj, cb, LV_EVENT_CLICKED, row);
    lv_obj_t *label = lv_label_create(obj);
    lv_label_set_text_static(label, text);
    lv_obj_center(label);
}

static void add_row(volume_dialog_t *dlg, const char *program) {
    for (int i = 0; i < dlg->row_count; ++i) {
        if (SDL_strcasecmp(dlg->rows[i].program, program) == 0) {
            return;
        }
    }
    if (dlg->row_count >= ROWS_MAX || SDL_strlen(program) >= STREAM_VOLUME_NAME_MAX) {
        return;
    }
    volume_row_t *row = &dlg->rows[dlg->row_count++];
    row->dlg = dlg;
    SDL_strlcpy(row->program, program, sizeof(row->program));

    lv_obj_t *btn = lv_btn_create(lv_msgbox_get_content(dlg->msgbox));
    lv_obj_set_size(btn, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_ver(btn, lv_dpx(4), 0);
    lv_obj_set_style_pad_hor(btn, lv_dpx(8), 0);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_add_event_cb(btn, row_key_cb, LV_EVENT_KEY, row);
    lv_obj_add_event_cb(btn, row_click_cb, LV_EVENT_SHORT_CLICKED, row);
    lv_obj_add_event_cb(btn, cancel_cb, LV_EVENT_CANCEL, dlg);

    lv_obj_t *name = lv_label_create(btn);
    lv_obj_set_flex_grow(name, 1);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    const size_t length = SDL_strlen(program);
    if (length == 0) {
        lv_label_set_text(name, locstr("PC volume"));
    } else {
        const bool exe = length > 4 && SDL_strcasecmp(program + length - 4, ".exe") == 0;
        lv_label_set_text_fmt(name, "%.*s", (int) (exe ? length - 4 : length), program);
    }
    step_button(btn, "-", minus_cb, row);
    row->value = lv_label_create(btn);
    lv_obj_set_width(row->value, lv_dpx(110));
    lv_obj_set_style_text_align(row->value, LV_TEXT_ALIGN_CENTER, 0);
    step_button(btn, "+", plus_cb, row);
    row_refresh(row);
}

/* ------------------------------------------------------- the PC's programs */

static void fetch_free(volume_fetch_t *fetch) {
    free(fetch->text);
    free(fetch);
}

static void fetch_done(volume_fetch_t *fetch) {
    volume_dialog_t *dlg = fetch->dlg;
    if (dlg != NULL) {
        dlg->fetch = NULL;
        /* "program 100 discord.exe" per line (Umbra, src/stream_volume.cpp). */
        char *next = NULL;
        for (char *line = fetch->text; line != NULL && *line != '\0'; line = next) {
            next = strchr(line, '\n');
            if (next != NULL) {
                *next++ = '\0';
            }
            int level = 0, name_at = 0;
            if (sscanf(line, "program %d %n", &level, &name_at) == 1 && name_at > 0 && line[name_at] != '\0') {
                add_row(dlg, line + name_at);
            }
        }
        lv_label_set_text(dlg->note, fetch->result != GS_OK
                                     ? locstr("This PC did not answer, so only programs set before are listed.")
                                     : locstr("A program missing here? Let it play a sound on the PC, then open this "
                                              "again."));
    }
    fetch_free(fetch);
}

/* Worker thread. */
static int fetch_run(volume_fetch_t *fetch) {
    fetch->result = GS_ERROR;
    const pclist_t *node = pcmanager_node(pcmanager, &fetch->uuid);
    GS_CLIENT client = app_gs_client_new(fetch->app);
    if (client != NULL) {
        if (node != NULL && node->server != NULL) {
            fetch->result = gs_get_host_volumes(client, node->server, &fetch->text);
        }
        gs_destroy(client);
    }
    return fetch->result;
}

static void fetch_finalize(volume_fetch_t *fetch, int result) {
    (void) result;
    if (!app_bus_post(fetch->app, (bus_actionfunc) fetch_done, fetch)) {
        fetch_free(fetch);              /* the app is going away, and the dialog with it */
    }
}

static void fetch_begin(volume_dialog_t *dlg) {
    volume_fetch_t *fetch = calloc(1, sizeof(*fetch));
    if (fetch == NULL) {
        return;
    }
    fetch->dlg = dlg;
    fetch->app = global;
    fetch->uuid = dlg->uuid;
    dlg->fetch = fetch;
    executor_submit(global->backend.executor, (executor_action_cb) fetch_run, (executor_cleanup_cb) fetch_finalize,
                    fetch);
}

/* -------------------------------------------------------------- the dialog */

static void deleted_cb(lv_event_t *e) {
    volume_dialog_t *dlg = lv_event_get_user_data(e);
    if (dlg->fetch != NULL) {
        dlg->fetch->dlg = NULL;
    }
    pcmanager_save_known_hosts(pcmanager);
    if (dlg->on_closed != NULL) {
        dlg->on_closed(dlg->userdata);
    }
    SDL_free(dlg);
}

static void button_cb(lv_event_t *e) {
    volume_dialog_t *dlg = lv_event_get_user_data(e);
    if (lv_event_get_current_target(e) == dlg->msgbox) {
        lv_msgbox_close_async(dlg->msgbox);
    }
}

static lv_obj_t *text_line(lv_obj_t *parent, const char *text) {
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, lv_theme_get_font_small(label), 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_text(label, text);
    return label;
}

void volume_dialog_open(const uuidstr_t *uuid, void (*on_closed)(void *), void *userdata) {
    const pclist_t *node = pcmanager_node(pcmanager, uuid);
    if (node == NULL || node->server == NULL) {
        return;
    }
    volume_dialog_t *dlg = SDL_calloc(1, sizeof(*dlg));
    if (dlg == NULL) {
        return;
    }
    dlg->uuid = *uuid;
    dlg->on_closed = on_closed;
    dlg->userdata = userdata;

    char title[160];
    SDL_snprintf(title, sizeof(title), locstr("Volume while streaming from %s"),
                 node->server->hostname != NULL ? node->server->hostname : locstr("this PC"));
    static const char *btns[] = {translatable("Close"), ""};
    dlg->msgbox = lv_msgbox_create_i18n(NULL, title, NULL, btns, false);
    lv_obj_add_event_cb(dlg->msgbox, deleted_cb, LV_EVENT_DELETE, dlg);
    lv_obj_add_event_cb(dlg->msgbox, button_cb, LV_EVENT_VALUE_CHANGED, dlg);
    lv_obj_set_style_max_width(dlg->msgbox, LV_PCT(70), 0);
    lv_obj_set_width(dlg->msgbox, LV_PCT(70));
    lv_obj_set_style_max_height(dlg->msgbox, LV_PCT(90), 0);
    lv_obj_t *content = lv_msgbox_get_content(dlg->msgbox);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(content, lv_dpx(4), 0);
    lv_obj_set_style_pad_all(content, lv_dpx(4), 0);        /* room for the focus ring */

    text_line(content, locstr("Set when a stream from this PC starts; the old volumes come back when it ends. "
                              "Left/right changes a level, OK turns it on or off."));
    const bool supported = umbra_stream_volume_on_host(uuid);
    dlg->note = text_line(content, supported ? locstr("Loading this PC's programs...")
                                             : locstr("Needs a newer Umbra on this PC, or the PC is asleep: levels "
                                                      "set here are kept, and used once Umbra supports them."));
    lv_obj_set_style_text_opa(dlg->note, LV_OPA_70, 0);
    add_row(dlg, "");
    for (int i = 0; i < node->volume.program_count; ++i) {
        add_row(dlg, node->volume.programs[i].name);
    }
    lv_group_focus_obj(lv_obj_get_parent(dlg->rows[0].value));
    if (supported) {
        fetch_begin(dlg);
    }
    lv_obj_center(dlg->msgbox);
}
