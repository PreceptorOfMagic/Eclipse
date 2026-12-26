#include "unity.h"

#include <math.h>
#include <string.h>

#include "plugins/plugin_json.h"

void setUp(void) {}
void tearDown(void) {}

static plugin_json_value_t doc(const char *text) {
    return (plugin_json_value_t) {text, strlen(text)};
}

static bool valid(const char *text) {
    return plugin_json_valid(text, strlen(text));
}

static void test_writes_escaped_text(void) {
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"a\":");
    plugin_json_string(&json, "q\"b\\n\n\x01 \xC3\xA9 \xFF \xED\xA0\x80", 16);
    plugin_json_raw(&json, ",\"n\":");
    plugin_json_string(&json, NULL, 0);
    plugin_json_raw(&json, ",\"x\":");
    plugin_json_number(&json, -0.125);
    plugin_json_raw(&json, "}");
    TEST_ASSERT_FALSE(json.failed);
    TEST_ASSERT_TRUE(plugin_json_valid(json.data, json.length));
    TEST_ASSERT_EQUAL_STRING("{\"a\":\"q\\\"b\\\\n\\u000a\\u0001 \xC3\xA9 \xEF\xBF\xBD "
                             "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\",\"n\":null,\"x\":-0.125}", json.data);
    plugin_json_number(&json, NAN);
    TEST_ASSERT_TRUE(json.failed);
    plugin_json_free(&json);
}

static void test_rejects_broken_documents(void) {
    TEST_ASSERT_TRUE(valid(" {\"a\":[1,-2.5e+3,true,null,{}],\"b\":\"\\u00e9\\n\"} "));
    const char *const broken[] = {"", "{", "{\"a\":1,}", "[1 2]", "01", "1.", "-", "\"a", "\"\\x\"", "\"\\u12g4\"",
                                  "{a:1}", "{} {}", "tru", "\"\n\"", "\"\xFF\"", "nul", "[1,]"};
    for (size_t i = 0; i < sizeof(broken) / sizeof(broken[0]); ++i) {
        TEST_ASSERT_FALSE_MESSAGE(valid(broken[i]), broken[i]);
    }
    char deep[201];
    memset(deep, '[', 100);
    memset(deep + 100, ']', 100);
    deep[200] = '\0';
    TEST_ASSERT_FALSE(valid(deep));
    TEST_ASSERT_FALSE(plugin_json_valid(NULL, 0));
}

static void test_reads_members(void) {
    const plugin_json_value_t root = doc("{\"skip\":{\"n\":1},\"n\": 42 ,\"s\":\"\\ud83d\\ude00\\u00e9\\\"\",\"t\":true}");
    int64_t n = 0;
    char text[16];
    TEST_ASSERT_TRUE(plugin_json_int(plugin_json_get(root, "n"), 0, 100, &n));
    TEST_ASSERT_EQUAL_INT(42, n);
    TEST_ASSERT_FALSE(plugin_json_int(plugin_json_get(root, "n"), 0, 41, &n));
    TEST_ASSERT_FALSE(plugin_json_int(plugin_json_get(root, "s"), 0, 100, &n));
    TEST_ASSERT_FALSE(plugin_json_int(plugin_json_get(root, "none"), 0, 100, &n));
    TEST_ASSERT_TRUE(plugin_json_copy(plugin_json_get(root, "s"), text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("\xF0\x9F\x98\x80\xC3\xA9\"", text);
    TEST_ASSERT_FALSE(plugin_json_copy(plugin_json_get(root, "s"), text, 7));
    TEST_ASSERT_TRUE(plugin_json_bool(plugin_json_get(root, "t"), false));
    TEST_ASSERT_TRUE(plugin_json_bool(plugin_json_get(root, "none"), true));
    TEST_ASSERT_TRUE(plugin_json_is_object(plugin_json_get(root, "skip")));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_writes_escaped_text);
    RUN_TEST(test_rejects_broken_documents);
    RUN_TEST(test_reads_members);
    return UNITY_END();
}
