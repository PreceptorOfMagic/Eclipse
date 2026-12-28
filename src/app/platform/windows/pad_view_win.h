#pragma once

#include <stdbool.h>
#include <stddef.h>

/** Lines for the diagnostic report: the game controllers Windows itself has (XInput slots, raw input, Xbox devices). */
void pad_view_describe(char *buf, size_t len);
