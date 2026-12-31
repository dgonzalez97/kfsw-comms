#ifndef KFSW_COMMS_UART_INTERNAL_H
#define KFSW_COMMS_UART_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <csp/csp_interface.h>

/* Open every KISS link on its own. Returns the first error; the counts say how
 * many links work and how many do not. A failed link is not registered.
 */
int kfsw_uart_open_all(uint8_t *open_links, uint8_t *failed_links);
#if CONFIG_KFSW_CSP_UART_CODEC
int kfsw_uart_codec_attach(csp_iface_t *iface);
/* False when a codec is registered for another link name. */
bool kfsw_uart_codec_selects(const char *name);
#endif

#endif
