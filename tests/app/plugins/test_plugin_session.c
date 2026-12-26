/*
 * The host layer against the SDK's real plugin manager and a real, separately compiled plugin (test_provider.c):
 * packaging, the handshake, pictures, sound, messages, input reports, and every way a session can end.
 */
#include "unity.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "plugins/plugin_host.h"
#include "plugins/plugin_input.h"
#include "plugins/plugin_session.h"
#include "plugins/plugin_stage.h"

#define REPLY "{\"video\":{\"width\":640,\"height\":368,\"fps\":60,\"profile\":\"h264\"},\"contacts\":true," \
              "\"audio\":{\"rate\":48000,\"channels\":2}}"

static char root[256], log_path[300];
static struct {
    int pictures, keys, sound_frames, pulses, messages, connected, stop_after;
    bool refuse_third, quit, decoder_dead;
    char last[128];
} seen;

static void put_file(const char *path, const char *text, size_t length) {
    FILE *file = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(file);
    fwrite(text, 1, length, file);
    fclose(file);
}

static char *read_log(void) {
    static char text[1 << 16];
    FILE *file = fopen(log_path, "rb");
    const size_t n = file != NULL ? fread(text, 1, sizeof(text) - 1, file) : 0;
    text[n] = '\0';
    if (file != NULL) {
        fclose(file);
    }
    return text;
}

static bool stopped(void *context) {
    (void) context;
    return seen.stop_after > 0 && seen.pictures >= seen.stop_after;
}
static void tick(void *context) { (void) context; }
static bool quitting(void *context) { (void) context; return seen.quit; }
static bool prepare(void *context, const plugin_stream_t *stream) {
    (void) context;
    TEST_ASSERT_EQUAL_INT(640, stream->width);
    TEST_ASSERT_EQUAL_INT(VIDEO_FORMAT_H264, stream->format);
    return true;
}
static void connected(void *context) {
    (void) context;
    seen.connected++;
    /* What the app's input threads do during a stream. */
    stream_send_keyboard((short) 0x8041, KEY_ACTION_DOWN, MODIFIER_SHIFT);
    stream_send_mouse_move(3, 4);
    stream_send_mouse_move(-1, 2);
    stream_send_high_res_scroll(60);
    stream_send_high_res_scroll(60);
    stream_send_text("\xC3\xA9\"", 3);
    stream_send_pad_arrival(0, 1, LI_CTYPE_XBOX, 0xFFFFFFFF, LI_CCAP_RUMBLE);
    stream_send_pad_arrival(1, 3, LI_CTYPE_PS, 0xFFFFFFFF, LI_CCAP_GYRO);
    stream_send_pad_state(1, 3, A_FLAG, 0, 9, 1, 2, 3, 4);
    stream_send_pad_state(1, 3, A_FLAG, 0, 9, 1, 2, 3, 5);
    stream_send_pad_motion(1, LI_MOTION_TYPE_GYRO, 1.5f, 0, -2);
    stream_send_touch(LI_TOUCH_EVENT_DOWN, 7, 0.5f, 0.25f, 1, 0, 0, 0);
    stream_send_pad_state(1, 1, 0, 0, 0, 0, 0, 0, 0);
}
static int picture(void *context, const plugin_picture_t *picture) {
    (void) context;
    if (seen.decoder_dead) {
        return -1;
    }
    if (seen.refuse_third && seen.pictures == 2) {
        seen.refuse_third = false;
        return 1;
    }
    TEST_ASSERT_EQUAL_INT(0, memcmp(picture->data, "\0\0\0\1", 4));
    seen.pictures++;
    seen.keys += picture->independent;
    return 0;
}
static int sound(void *context, const int16_t *samples, int frames, int channels, int rate) {
    (void) context;
    TEST_ASSERT_EQUAL_INT(2, channels);
    TEST_ASSERT_EQUAL_INT(48000, rate);
    TEST_ASSERT_EQUAL_INT(3000, abs(samples[0]));
    seen.sound_frames += frames;
    return 0;
}
static bool sound_clock(void *context, M7AudioClockV1 *clock) { (void) context; (void) clock; return false; }
static void pulse(void *context, uint16_t low, uint16_t high, uint16_t ms) {
    (void) context;
    TEST_ASSERT_EQUAL_INT(1000, low);
    TEST_ASSERT_EQUAL_INT(2000, high);
    TEST_ASSERT_EQUAL_INT(50, ms);
    seen.pulses++;
}
static bool message(void *context, plugin_json_value_t message) {
    (void) context;
    char kind[32];
    TEST_ASSERT_TRUE(plugin_json_copy(plugin_json_get(message, "kind"), kind, sizeof(kind)));
    plugin_json_copy(plugin_json_get(message, "text"), seen.last, sizeof(seen.last));
    seen.messages++;
    return strcmp(kind, "nonsense") != 0;
}

static const plugin_sink_t sink = {NULL, stopped, tick, quitting, prepare, connected, picture, sound, sound_clock,
                                   pulse, message};
static const char request[] = "{\"address\":\"test\",\"invocation\":{\"kind\":\"coop\"}}";

static plugin_result_t run(void) {
    const plugin_result_t result = plugin_session_run(request, sizeof(request) - 1, &sink);
    stream_link_set(NULL);
    return result;
}

void setUp(void) {
    memset(&seen, 0, sizeof(seen));
    unlink(log_path);
    setenv("ECLIPSE_TEST_REPLY", REPLY, 1);
    unsetenv("ECLIPSE_TEST_REFUSE");
    unsetenv("ECLIPSE_TEST_NO_START");
    unsetenv("ECLIPSE_TEST_END_AFTER");
    unsetenv("ECLIPSE_TEST_FAIL_AFTER");
}
void tearDown(void) {}

/** Plugins as an Android package carries them: bindings here, lib<id>.so there. */
static void test_stages_and_finds_the_plugins(void) {
    char plugins[280], path[600], data[280];
    TEST_ASSERT_FALSE(plugin_host_has_session_provider());
    snprintf(plugins, sizeof(plugins), "%s/plugins", root);
    snprintf(data, sizeof(data), "%s/data", root);
    mkdir(plugins, 0755);
    const char *const slots[] = {"host-provider", "session-provider"};
    for (int i = 0; i < 2; ++i) {
        char binding[200];
        const int n = snprintf(binding, sizeof(binding), "{\"contract\":\"%s/1\",\"id\":\"core.%s.eclipse-test\","
                                                         "\"name\":\"Test\"}", slots[i], slots[i]);
        snprintf(path, sizeof(path), "%s/%s.json", plugins, slots[i]);
        put_file(path, binding, (size_t) n);
    }
    TEST_ASSERT_FALSE(plugin_stage(plugins, root));       /* no libraries there */
    TEST_ASSERT_TRUE(plugin_stage(plugins, TEST_PROVIDER_DIR));
    TEST_ASSERT_TRUE(plugin_stage(plugins, TEST_PROVIDER_DIR));
    snprintf(path, sizeof(path), "%s/core.session-provider.eclipse-test.so", plugins);
    TEST_ASSERT_EQUAL_INT(0, access(path, R_OK));
    TEST_ASSERT_TRUE(plugin_host_init(data, plugins));
    TEST_ASSERT_TRUE(plugin_host_has_session_provider());
}

static void test_plays_until_stopped(void) {
    seen.stop_after = 80;
    seen.quit = true;
    seen.refuse_third = true;
    TEST_ASSERT_EQUAL_INT(PLUGIN_ENDED, run());
    TEST_ASSERT_EQUAL_INT(80, seen.pictures);
    TEST_ASSERT_GREATER_THAN_INT(1, seen.keys);
    TEST_ASSERT_GREATER_THAN_INT(40000, seen.sound_frames);
    TEST_ASSERT_EQUAL_INT(1, seen.pulses);
    TEST_ASSERT_EQUAL_INT(3, seen.messages);
    TEST_ASSERT_EQUAL_STRING("A \xE2\x80\x9Ctest\xE2\x80\x9D stream", seen.last);
    const char *text = read_log();
    TEST_ASSERT_NOT_NULL(strstr(text, "authorize {\"address\":\"test\""));
    TEST_ASSERT_NOT_NULL(strstr(text, "refused 3\n"));
    TEST_ASSERT_NOT_NULL(strstr(text, "messages 0 -1 -1 0\npulses 0 -1\n"));
    TEST_ASSERT_NOT_NULL(strstr(text, "event {\"kind\":\"key\",\"code\":65,\"down\":true,\"modifiers\":1}\n"
                                      "event {\"kind\":\"move\",\"x\":2,\"y\":6}\n"
                                      "event {\"kind\":\"scroll\",\"x\":0,\"y\":0,\"fine\":[0,60]}\n"
                                      "event {\"kind\":\"scroll\",\"x\":0,\"y\":1,\"fine\":[0,60]}\n"
                                      "event {\"kind\":\"text\",\"text\":\"\xC3\xA9\\\"\"}\n"
                                      "event {\"kind\":\"controller\",\"family\":1,\"touchpad\":false,"
                                      "\"capabilities\":2}\n"
                                      "event {\"kind\":\"pad\",\"active\":true,"));
    /* Two moves of one stick are one report; the button's own report stays. */
    TEST_ASSERT_NULL(strstr(text, "\"ry\":4}"));
    TEST_ASSERT_NOT_NULL(strstr(text, "\"state\":{\"buttons\":4096,\"lt\":0,\"rt\":9,\"lx\":1,\"ly\":2,\"rx\":3,"
                                      "\"ry\":5}},null"));
    TEST_ASSERT_NOT_NULL(strstr(text, "{\"kind\":\"motion\",\"pad\":1,\"sensor\":2,\"value\":[1.5,0,-2]}"));
    TEST_ASSERT_NOT_NULL(strstr(text, "{\"kind\":\"contact\",\"pen\":false,\"phase\":1,\"id\":7,\"x\":0.5,"));
    TEST_ASSERT_NOT_NULL(strstr(text, "{\"kind\":\"additional\",\"pads\":[null,null"));
    const char *quit = strstr(text, "event {\"kind\":\"quit\"}\nstop after ");
    TEST_ASSERT_NOT_NULL(quit);
    TEST_ASSERT_NOT_NULL(strstr(quit, "close session-provider\n"));
}

static void test_other_ends(void) {
    setenv("ECLIPSE_TEST_END_AFTER", "3", 1);
    TEST_ASSERT_EQUAL_INT(PLUGIN_ENDED, run());
    TEST_ASSERT_NULL(strstr(read_log(), "\"quit\""));
    unsetenv("ECLIPSE_TEST_END_AFTER");

    unlink(log_path);
    setenv("ECLIPSE_TEST_FAIL_AFTER", "3", 1);
    TEST_ASSERT_EQUAL_INT(PLUGIN_FAILED, run());
    TEST_ASSERT_EQUAL_STRING("The second PC went away.", seen.last);
    TEST_ASSERT_NOT_NULL(strstr(read_log(), "stop after 3"));
    unsetenv("ECLIPSE_TEST_FAIL_AFTER");

    seen.decoder_dead = true;
    TEST_ASSERT_EQUAL_INT(PLUGIN_FAILED, run());
    seen.decoder_dead = false;

    unlink(log_path);
    setenv("ECLIPSE_TEST_NO_START", "1", 1);
    TEST_ASSERT_EQUAL_INT(PLUGIN_NOT_STARTED, run());
    TEST_ASSERT_NULL(strstr(read_log(), "stop"));
    TEST_ASSERT_NOT_NULL(strstr(read_log(), "close session-provider"));

    setenv("ECLIPSE_TEST_REPLY", "{\"video\":{\"width\":640,\"height\":368,\"fps\":60,\"profile\":\"vp9\"}}", 1);
    TEST_ASSERT_EQUAL_INT(PLUGIN_UNSUPPORTED, run());
    setenv("ECLIPSE_TEST_DISAGREE", "1", 1);
    TEST_ASSERT_EQUAL_INT(PLUGIN_REFUSED, run());
    TEST_ASSERT_EQUAL_STRING("PC-B is asleep.", seen.last);
    unsetenv("ECLIPSE_TEST_DISAGREE");
    setenv("ECLIPSE_TEST_REFUSE", "1", 1);
    TEST_ASSERT_EQUAL_INT(PLUGIN_REFUSED, run());
}

static void test_reads_replies(void) {
    plugin_stream_t stream;
    const char *hdr = "{\"video\":{\"width\":3840,\"height\":2160,\"fps\":120,\"profile\":\"hevc10-hdr\"}}";
    TEST_ASSERT_TRUE(plugin_session_read_reply(hdr, strlen(hdr), &stream));
    TEST_ASSERT_TRUE(stream.hdr);
    TEST_ASSERT_EQUAL_INT(VIDEO_FORMAT_H265_MAIN10, stream.format);
    const char *none = "{\"video\":null}";
    TEST_ASSERT_TRUE(plugin_session_read_reply(none, strlen(none), &stream));
    TEST_ASSERT_FALSE(stream.video);
    const char *const bad[] = {"{}", "[]", "{\"video\":{}}", "{\"video\":null,\"audio\":{\"rate\":1}}",
                               "{\"video\":{\"width\":640,\"height\":368,\"fps\":60,\"profile\":\"hevc-hdr\"}}"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        TEST_ASSERT_FALSE_MESSAGE(plugin_session_read_reply(bad[i], strlen(bad[i]), &stream), bad[i]);
    }
}

static void test_a_full_queue_fails_the_session(void) {
    plugin_input_open(false);
    for (int i = 0; i < 1024; ++i) {
        TEST_ASSERT_EQUAL_INT(0, plugin_input_ops.keyboard((short) (0x8000 | (i & 0x7F)), KEY_ACTION_DOWN, 0));
    }
    TEST_ASSERT_FALSE(plugin_input_failed());
    TEST_ASSERT_EQUAL_INT(LI_ERR_UNSUPPORTED, plugin_input_ops.touch(LI_TOUCH_EVENT_DOWN, 0, 0, 0, 0, 0, 0, 0));
    plugin_input_ops.keyboard(0x41, KEY_ACTION_UP, 0);
    TEST_ASSERT_TRUE(plugin_input_failed());
    plugin_input_open(false);
    TEST_ASSERT_FALSE(plugin_input_failed());
    size_t length;
    TEST_ASSERT_NULL(plugin_input_take(&length));
    plugin_input_close();
}

int main(int argc, char *argv[]) {
    TEST_ASSERT_EQUAL_INT(2, argc);
    const char *tmp = getenv("TMPDIR");
    snprintf(root, sizeof(root), "%s/eclipse-plugins-XXXXXX", tmp != NULL ? tmp : "/tmp");
    if (mkdtemp(root) == NULL) {
        return 1;
    }
    snprintf(log_path, sizeof(log_path), "%s/log", root);
    setenv("ECLIPSE_TEST_LOG", log_path, 1);
    setenv("ECLIPSE_TEST_STREAM", argv[1], 1);
    UNITY_BEGIN();
    RUN_TEST(test_stages_and_finds_the_plugins);
    RUN_TEST(test_plays_until_stopped);
    RUN_TEST(test_other_ends);
    RUN_TEST(test_reads_replies);
    RUN_TEST(test_a_full_queue_fails_the_session);
    const int failures = UNITY_END();
    plugin_host_deinit();
    char command[300];
    snprintf(command, sizeof(command), "rm -rf '%s'", root);
    return system(command) != 0 || failures != 0;
}
