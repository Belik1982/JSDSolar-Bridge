#pragma once

#include <stddef.h>

void log_buffer_init(void);
size_t log_buffer_read(char *out, size_t max_len);
