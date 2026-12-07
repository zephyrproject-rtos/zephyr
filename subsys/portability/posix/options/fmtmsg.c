/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <fmtmsg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/sys/util.h>

/* the components MSGVERB may select */
#define V_LABEL    0x01
#define V_SEVERITY 0x02
#define V_TEXT     0x04
#define V_ACTION   0x08
#define V_TAG      0x10
#define V_ALL      (V_LABEL | V_SEVERITY | V_TEXT | V_ACTION | V_TAG)

static int msgverb(void)
{
	static const struct {
		const char *name;
		int bit;
	} comps[] = {
		{"label", V_LABEL}, {"severity", V_SEVERITY}, {"text", V_TEXT},
		{"action", V_ACTION}, {"tag", V_TAG},
	};
	const char *v = getenv("MSGVERB");
	int mask = 0;

	if (v == NULL || *v == '\0') {
		return V_ALL;
	}

	/* colon-separated component names; anything else selects the whole message */
	while (*v != '\0') {
		const char *end = strchr(v, ':');
		size_t len = (end != NULL) ? (size_t)(end - v) : strlen(v);
		int bit = 0;

		for (size_t i = 0; i < ARRAY_SIZE(comps); i++) {
			if (strlen(comps[i].name) == len &&
			    strncmp(comps[i].name, v, len) == 0) {
				bit = comps[i].bit;
				break;
			}
		}
		if (bit == 0) {
			return V_ALL;
		}
		mask |= bit;
		if (end == NULL) {
			break;
		}
		v = end + 1;
	}

	return (mask != 0) ? mask : V_ALL;
}

static const char *severity_name(int severity)
{
	switch (severity) {
	case MM_HALT:
		return "HALT";
	case MM_ERROR:
		return "ERROR";
	case MM_WARNING:
		return "WARNING";
	case MM_INFO:
		return "INFO";
	default:
		return NULL;
	}
}

int fmtmsg(long classification, const char *label, int severity, const char *text,
	   const char *action, const char *tag)
{
	const char *sev = severity_name(severity);
	int verb = msgverb();
	const char *sep = "";
	bool any = false;
	int ret = 0;

	if ((classification & (MM_PRINT | MM_CONSOLE)) == 0) {
		return MM_OK;
	}

	/* the console is the standard error stream: one display serves both requests */
	if ((verb & V_LABEL) != 0 && label != NULL) {
		ret |= fprintf(stderr, "%s", label) < 0;
		sep = ": ";
		any = true;
	}
	if ((verb & V_SEVERITY) != 0 && sev != NULL) {
		ret |= fprintf(stderr, "%s%s", sep, sev) < 0;
		sep = ": ";
		any = true;
	}
	if ((verb & V_TEXT) != 0 && text != NULL) {
		ret |= fprintf(stderr, "%s%s", sep, text) < 0;
		any = true;
	}
	if (any) {
		ret |= fputc('\n', stderr) == EOF;
	}

	if (((verb & V_ACTION) != 0 && action != NULL) ||
	    ((verb & V_TAG) != 0 && tag != NULL)) {
		ret |= fprintf(stderr, "TO FIX: ") < 0;
		if ((verb & V_ACTION) != 0 && action != NULL) {
			ret |= fprintf(stderr, "%s", action) < 0;
		}
		if ((verb & V_TAG) != 0 && tag != NULL) {
			ret |= fprintf(stderr, "%s%s", (action != NULL) ? " " : "", tag) < 0;
		}
		ret |= fputc('\n', stderr) == EOF;
	}

	if (ret != 0) {
		return ((classification & MM_PRINT) != 0) ? MM_NOMSG : MM_NOCON;
	}

	return MM_OK;
}
