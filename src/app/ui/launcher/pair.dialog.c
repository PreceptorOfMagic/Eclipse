#include "app.h"
#include "launcher.controller.h"
#include "lvgl/util/lv_app_utils.h"
#include "platform/this_pc.h"

#include "errors.h"
#include "util/i18n.h"
#include "ui/root.h"

typedef struct {
    lv_fragment_t base;
    uuidstr_t uuid;
    char pin[8];

    lv_obj_t *message_label;
    lv_obj_t *pin_label;
    lv_obj_t *btns;
} pair_dialog_controller_t;

static void pair_controller_ctor(lv_fragment_t *self, void *args);

static void pair_controller_dtor(lv_fragment_t *self);

static lv_obj_t *pair_dialog(lv_fragment_t *self, lv_obj_t *parent);

static void pair_result_cb(int result, const char *error, const uuidstr_t *uuid, void *userdata);

static void dialog_cb(lv_event_t *event);

const lv_fragment_class_t pair_dialog_class = {
        .constructor_cb = pair_controller_ctor,
        .destructor_cb = pair_controller_dtor,
        .create_obj_cb = pair_dialog,
        .instance_size = sizeof(pair_dialog_controller_t),
};

void pair_dialog_open(const uuidstr_t *uuid) {
    lv_fragment_t *fragment = lv_fragment_create(&pair_dialog_class, (void *) uuid);
    lv_obj_t *msgbox = lv_fragment_create_obj(fragment, NULL);
    lv_obj_add_event_cb(msgbox, ui_cb_destroy_fragment, LV_EVENT_DELETE, fragment);
}

static void pair_controller_ctor(lv_fragment_t *self, void *args) {
    pair_dialog_controller_t *controller = (pair_dialog_controller_t *) self;
    controller->uuid = *(const uuidstr_t *) args;
}

static void pair_controller_dtor(lv_fragment_t *self) {
    LV_UNUSED(self);
}

static lv_obj_t *pair_dialog(lv_fragment_t *self, lv_obj_t *parent) {
    LV_UNUSED(parent);
    pair_dialog_controller_t *controller = (pair_dialog_controller_t *) self;
    static const char *btn_texts[] = {translatable("OK"), ""};
    lv_obj_t *dialog = lv_msgbox_create_i18n(NULL, locstr("Pairing"), NULL, btn_texts, false);

    controller->btns = lv_msgbox_get_btns(dialog);
    lv_obj_add_flag(controller->btns, LV_OBJ_FLAG_HIDDEN);

    if (!pcmanager_pair(pcmanager, &controller->uuid, controller->pin, pair_result_cb, controller)) {
        lv_msgbox_close_async(dialog);
        return dialog;
    }
    lv_obj_t *content = lv_msgbox_get_content(dialog);
    lv_obj_set_layout(content, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *message_label = lv_label_create(content);
    lv_obj_set_size(message_label, LV_PCT(100), LV_SIZE_CONTENT);
    lv_label_set_long_mode(message_label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(message_label, locstr("Enter PIN code on your computer."));
    controller->message_label = message_label;

    lv_obj_t *pin_label = lv_label_create(content);
    lv_obj_set_style_text_font(pin_label, &lv_font_montserrat_48, 0);
    lv_obj_set_style_pad_top(pin_label, lv_dpx(15), 0);
    lv_label_set_text(pin_label, controller->pin);
    controller->pin_label = pin_label;

    lv_obj_add_event_cb(dialog, dialog_cb, LV_EVENT_VALUE_CHANGED, controller);
    lv_obj_center(dialog);
    return dialog;
}

static void pair_result_cb(int result, const char *error, const uuidstr_t *uuid, void *userdata) {
    pair_dialog_controller_t *controller = (pair_dialog_controller_t *) userdata;
    if (result == GS_OK) {
        /* SAVED NOW, not at exit: the co-op helper is a process of its own and knows a PC only from hosts.ini, so a
         * co-op start right after pairing failed with "no longer paired with this client" (2026-12-23). */
        pcmanager_save_known_hosts(pcmanager);
        /* THIS PC is a co-op host only (#39), so pairing it (D15) must not make it the launcher's
         * host. Nothing else on screen changes then, so say that it worked and where it is used. */
        const pclist_t *node = uuid != NULL ? pcmanager_node(pcmanager, uuid) : NULL;
        if (node != NULL && node->server != NULL && local_host_is_this_pc(node->server->serverInfo.address)) {
            char text[256];
            snprintf(text, sizeof(text), locstr("%s is paired. Choose Co-op (two PCs) to use it."),
                     node->server->hostname != NULL ? node->server->hostname : locstr("this PC"));
            lv_obj_clear_flag(controller->btns, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(controller->message_label, text);
            lv_obj_add_flag(controller->pin_label, LV_OBJ_FLAG_HIDDEN);
            return;
        }
        launcher_fragment_t *launcher_controller = launcher_instance();
        if (launcher_controller) {
            launcher_select_server(launcher_controller, uuid);
        }
        lv_msgbox_close_async(controller->base.obj);
        return;
    }
    lv_obj_clear_flag(controller->btns, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(controller->message_label, error);
    lv_obj_add_flag(controller->pin_label, LV_OBJ_FLAG_HIDDEN);
}

static void dialog_cb(lv_event_t *event) {
    pair_dialog_controller_t *controller = lv_event_get_user_data(event);
    lv_obj_t *dialog = lv_event_get_current_target(event);
    if (dialog != controller->base.obj) { return; }
    if (lv_obj_has_flag(controller->btns, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    lv_msgbox_close_async(dialog);
}