#include <string.h>

#include "coop_json.h"
#include "unity.h"

void setUp(void) {}

void tearDown(void) {}

static coop_json_t parse(const char *text) { return coop_json_parse(text, strlen(text)); }

static void test_reads_a_request(void) {
    const coop_json_t root = parse(" {\"mode\":{\"width\":3840},\"hosts\":[{\"pads\":[0,2]},{\"name\":\"a \\\"b\\\" \\u00e9\"}],"
                                   "\"hdr\":true,\"none\":null} ");
    TEST_ASSERT_NOT_NULL(root.at);
    TEST_ASSERT_EQUAL_INT(3840, (int) coop_json_num(coop_json_get(coop_json_get(root, "mode"), "width"), 0));
    const coop_json_t hosts = coop_json_get(root, "hosts");
    TEST_ASSERT_EQUAL_INT(2, (int) coop_json_num(coop_json_at(coop_json_get(coop_json_at(hosts, 0), "pads"), 1), -1));
    char name[16];
    TEST_ASSERT_TRUE(coop_json_str(coop_json_get(coop_json_at(hosts, 1), "name"), name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("a \"b\" \xc3\xa9", name);
    TEST_ASSERT_TRUE(coop_json_bool(coop_json_get(root, "hdr"), false));
    TEST_ASSERT_TRUE(coop_json_null(coop_json_get(root, "none")));
    TEST_ASSERT_TRUE(coop_json_null(coop_json_get(root, "missing")));
    TEST_ASSERT_NULL(coop_json_at(hosts, 2).at);
}

/* Every shortened copy of a valid document must read as absent, whatever it ends in. */
static void test_truncated_input_is_absent(void) {
    static const char text[] = "{\"kind\":\"pad\",\"pad\":1,\"state\":{\"lx\":-1.5e3,\"x\":[true,null,\"\\u0041\\n\"]}}";
    for (size_t len = 0; len < sizeof(text) - 1; ++len) {
        TEST_ASSERT_NULL_MESSAGE(coop_json_parse(text, len).at, "a truncated document was accepted");
    }
    TEST_ASSERT_NOT_NULL(coop_json_parse(text, sizeof(text) - 1).at);
}

static void test_wrong_types_and_sizes(void) {
    const coop_json_t root = parse("{\"text\":\"long enough\",\"number\":7}");
    char small[4] = "abc";
    TEST_ASSERT_FALSE(coop_json_str(coop_json_get(root, "text"), small, sizeof(small)));
    TEST_ASSERT_EQUAL_STRING("", small);
    TEST_ASSERT_EQUAL_INT(-1, (int) coop_json_num(coop_json_get(root, "text"), -1));
    TEST_ASSERT_FALSE(coop_json_bool(coop_json_get(root, "number"), false));
    TEST_ASSERT_NULL(parse("{} {}").at);
}

static void test_quote_round_trip(void) {
    static const char text[] = "a\"b\\c\n\x01";
    char quoted[64], back[64];
    TEST_ASSERT_TRUE(coop_json_quote(text, quoted, sizeof(quoted)));
    TEST_ASSERT_TRUE(coop_json_str(parse(quoted), back, sizeof(back)));
    TEST_ASSERT_EQUAL_STRING(text, back);
    TEST_ASSERT_FALSE(coop_json_quote(text, quoted, 6));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_reads_a_request);
    RUN_TEST(test_truncated_input_is_absent);
    RUN_TEST(test_wrong_types_and_sizes);
    RUN_TEST(test_quote_round_trip);
    return UNITY_END();
}
