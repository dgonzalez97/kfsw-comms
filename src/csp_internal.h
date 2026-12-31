#ifndef KFSW_COMMS_CSP_INTERNAL_H
#define KFSW_COMMS_CSP_INTERNAL_H

#include <zephyr/kernel.h>

/* Finish controller changes and route updates before launching the router. */
extern struct k_mutex kfsw_csp_lifecycle_lock;

#endif
