#pragma once

#include <stdbool.h>

/**
 * Makes a directory the SDK's plugin manager accepts out of what an Android package can carry.
 *
 * The manager wants <slot>.json and the <id>.so it names side by side, as ordinary files in a directory nobody else
 * can write to. An APK can only install libraries named lib*.so, apart from everything else. So: @p directory holds
 * the bindings, and for each one lib<id>.so is copied from @p libraries to <id>.so (<library> for a binding that names
 * another one's). A copy that is already there and
 * has the same size is kept: the directory belongs to one installed version of the app.
 *
 * False when a binding cannot be read or its library is missing or cannot be copied; the reason is logged.
 */
bool plugin_stage(const char *directory, const char *libraries);
