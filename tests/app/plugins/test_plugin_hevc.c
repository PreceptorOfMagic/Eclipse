#include "unity.h"

#include "plugins/plugin_hevc.h"

void setUp(void) {}
void tearDown(void) {}

#define SHOWN(state, ...) plugin_hevc_shown(state, (const uint8_t[]) {__VA_ARGS__}, sizeof((const uint8_t[]) {__VA_ARGS__}))

static void test_reads_the_output_flag(void) {
    plugin_hevc_t state = {0};
    /* Without a parameter set that announces the flag, everything is shown. */
    TEST_ASSERT_TRUE(SHOWN(&state, 0, 0, 0, 1, 0x02, 0x01, 0xD3, 0x80));
    /* Picture parameter set 0 with output_flag_present_flag, then an IDR picture. */
    TEST_ASSERT_TRUE(SHOWN(&state, 0, 0, 0, 1, 0x44, 0x01, 0xD1, 0x80, 0, 0, 1, 0x26, 0x01, 0xAF, 0x80));
    TEST_ASSERT_FALSE(SHOWN(&state, 0, 0, 0, 1, 0x26, 0x01, 0xAD, 0x80));
    TEST_ASSERT_FALSE(SHOWN(&state, 0, 0, 0, 1, 0x02, 0x01, 0xD3, 0x80));
    TEST_ASSERT_TRUE(SHOWN(&state, 0, 0, 0, 1, 0x02, 0x01, 0xD7, 0x80));
    /* A new set without the flag. */
    TEST_ASSERT_TRUE(SHOWN(&state, 0, 0, 1, 0x44, 0x01, 0xC1, 0x80, 0, 0, 1, 0x02, 0x01, 0xD3, 0x80));
}

static void test_survives_nonsense(void) {
    plugin_hevc_t state = {0};
    TEST_ASSERT_TRUE(plugin_hevc_shown(&state, NULL, 0));
    TEST_ASSERT_TRUE(SHOWN(&state, 0, 0, 1, 0x44, 0x01));
    TEST_ASSERT_TRUE(SHOWN(&state, 0, 0, 1, 0x44, 0x01, 0, 0, 3, 0, 0, 3, 0, 0, 1, 0x02, 0x01, 0x80));
    TEST_ASSERT_TRUE(SHOWN(&state, 1, 2, 3, 4, 5, 6, 7, 8));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_reads_the_output_flag);
    RUN_TEST(test_survives_nonsense);
    return UNITY_END();
}
