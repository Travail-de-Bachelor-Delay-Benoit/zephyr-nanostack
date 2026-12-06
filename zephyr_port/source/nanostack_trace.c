/* SPDX-License-Identifier: MIT */

/*
 * Nanostack traces (mbed-trace: tr_error(), tr_warn(), tr_info(),
 * tr_debug()) forwarded to the Zephyr logging subsystem, so that they get
 * the Zephyr log levels, timestamps and backends.
 */

#include <string.h>

#include <zephyr/logging/log.h>

#include "mbed-trace/mbed_trace.h"

#include "zephyr_port.h"

LOG_MODULE_REGISTER(nanostack, CONFIG_NANOSTACK_LOG_LEVEL);

/* Length of the level tag that mbed-trace puts first: "[ERR ]", "[INFO]", ... */
#define TRACE_LEVEL_TAG_LEN 6

/*
 * mbed-trace gives a formatted line, "[INFO][grp ]: message", without its
 * level: the level is read back from the tag. The log message keeps the
 * group, "[grp ]: message".
 */
static void nanostack_trace_print(const char *line)
{
	const char *msg = line;

	if (strlen(line) >= TRACE_LEVEL_TAG_LEN && line[0] == '[') {
		msg = line + TRACE_LEVEL_TAG_LEN;
	}

	if (strncmp(line, "[ERR ]", TRACE_LEVEL_TAG_LEN) == 0) {
		LOG_ERR("%s", msg);
	} else if (strncmp(line, "[WARN]", TRACE_LEVEL_TAG_LEN) == 0) {
		LOG_WRN("%s", msg);
	} else if (strncmp(line, "[INFO]", TRACE_LEVEL_TAG_LEN) == 0) {
		LOG_INF("%s", msg);
	} else {
		LOG_DBG("%s", msg);
	}
}

/* Nanostack trace level matching CONFIG_NANOSTACK_LOG_LEVEL */
static uint8_t nanostack_trace_level(void)
{
	switch (CONFIG_NANOSTACK_LOG_LEVEL) {
	case LOG_LEVEL_ERR:
		return TRACE_ACTIVE_LEVEL_ERROR;
	case LOG_LEVEL_WRN:
		return TRACE_ACTIVE_LEVEL_WARN;
	case LOG_LEVEL_INF:
		return TRACE_ACTIVE_LEVEL_INFO;
	case LOG_LEVEL_DBG:
		return TRACE_ACTIVE_LEVEL_ALL;
	default:
		return TRACE_ACTIVE_LEVEL_NONE;
	}
}

int nanostack_trace_init(void)
{
	int ret = mbed_trace_init();

	if (ret != 0) {
		return -ENOMEM;
	}

	mbed_trace_print_function_set(nanostack_trace_print);
	mbed_trace_config_set(nanostack_trace_level());

	return 0;
}
