#ifndef UTIL_ENV_H
#define UTIL_ENV_H

#include <stdbool.h>
#include <unistd.h>

/**
 * Parse a bool from an environment variable.
 *
 * On success, the parsed value is returned. On error, false is returned.
 */
bool env_parse_bool(const char *option);

/**
 * Parse a bool from an environment variable, with a caller-chosen default.
 *
 * Unset and unparseable values return `default_value`. Unlike
 * env_parse_bool(), this suits options that default to enabled: an
 * unparseable value must not silently disable them.
 */
bool env_parse_bool_default(const char *option, bool default_value);

/**
 * Pick a choice from an environment variable.
 *
 * On success, the choice index is returned. On error, zero is returned.
 *
 * switches is a NULL-terminated array.
 */
size_t env_parse_switch(const char *option, const char **switches);

#endif
