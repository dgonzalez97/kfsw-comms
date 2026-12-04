#ifndef KFSW_COMMS_UART_H
#define KFSW_COMMS_UART_H

/**
 * @addtogroup kfsw_comms_uart
 * @{
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct kfsw_uart_info {
	const char *device_name;
	uint32_t baudrate;
	bool ready;
	bool interface_started;
	/** Receiver opened successfully, independently of codec-worker health. */
	bool receiver_opened;
	/** Idle-inclusive wrapping progress; freezes on a stalled polling receiver.
	 * For interrupt-driven RX, counts deferred worker batches.
	 */
	uint32_t rx_passes;
	const char *interface_name;
	uint16_t node;
	uint16_t prefix_length;
	uint32_t tx_packets;
	uint32_t rx_packets;
	uint32_t tx_errors;
	uint32_t rx_errors;
	uint32_t dropped_packets;
	uint32_t frame_errors;
	/** Whole frames admitted by the interrupt transport; not wire completions. */
	uint32_t tx_admitted;
	/** Frames whose final stop bit has completed according to the UART driver. */
	uint32_t tx_completed;
	/** Whole-frame admission refusals, including full queues and lock contention. */
	uint32_t tx_rejected;
	/** Admitted frames failed by a hardware error or completion deadline. */
	uint32_t tx_failed;
	/** Last asynchronous TX failure as a negative errno; zero before failure.
	 * TX remains disabled until reboot after such a failure. The
	 * UART info snapshot adds tx_failed to its tx_errors copy; CSP interface
	 * tx_error is unchanged. Read tx_rejected independently of CSP error
	 * propagation. These additional counters are zero on the libcsp polling backend.
	 */
	int32_t tx_last_error;
	/** Fatal uart_poll_in error; RX stays masked until reboot. */
	int32_t rx_last_error;
	/** Largest measured RX notification time, excluding TX service, in us. */
	uint32_t rx_irq_max_us;
	/** RX notifications exceeding the configured provisional ISR budget. */
	uint32_t rx_irq_over_budget;
};

typedef bool (*kfsw_uart_visitor_t)(const struct kfsw_uart_info *uart_info, void *context);

struct kfsw_uart_test_result {
	uint16_t peer;
	const char *interface_name;
	uint32_t round_trip_us;
};

/** Read the first CSP UART configuration for legacy one-interface callers. */
void kfsw_uart_get_info(struct kfsw_uart_info *info);

/** Visit every independently configured CSP KISS/UART interface. */
void kfsw_uart_visit(kfsw_uart_visitor_t visitor, void *context);

/**
 * Ping a peer and report the KISS/UART interface selected by the CSP route.
 * Returns CSP_ERR_NOTSUP when that route is not a UART, or the peer is this
 * node and the ping would never leave it.
 */
int kfsw_uart_test_peer(uint16_t peer, uint32_t timeout_ms,
			struct kfsw_uart_test_result *test_result);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
