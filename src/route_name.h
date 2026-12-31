#ifndef KFSW_COMMS_ROUTE_NAME_H
#define KFSW_COMMS_ROUTE_NAME_H

#include <stddef.h>
#include <csp/csp_interface.h>

/* A device name and its token in the route table have the same alphabet. */
static inline size_t route_name_length(const char *text)
{
	for (size_t i = 0U; i < CSP_IFLIST_NAME_MAX; i++) {
		const char c = text[i];

		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '-')) {
			return i;
		}
	}
	return 0U;
}

#endif
