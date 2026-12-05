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

/** State and counters of one CSP KISS/UART interface. */
struct kfsw_uart_info {
	/** Zephyr device name of the UART. */
	const char *device_name;
	/** Configured baud rate. */
	uint32_t baudrate;
	/** The UART device is ready. */
	bool ready;
	/** The CSP interface was added and its receiver started. */
	bool interface_started;
	/** Receiver opened successfully, independently of codec-worker health. */
	bool receiver_opened;
	/** Idle-inclusive wrapping progress; freezes on a stalled polling receiver.
	 * For interrupt-driven RX, counts deferred worker batches.
	 */
	uint32_t rx_passes;
	/** CSP interface name. */
	const char *interface_name;
	/** CSP address of this node on the interface. */
	uint16_t node;
	/** CSP netmask length of the interface. */
	uint16_t prefix_length;
	/** Packets sent, from the CSP interface counters. */
	uint32_t tx_packets;
	/** Packets received, from the CSP interface counters. */
	uint32_t rx_packets;
	/** Send errors, including tx_failed. */
	uint32_t tx_errors;
	/** Receive errors. */
	uint32_t rx_errors;
	/** Packets dropped by the interface. */
	uint32_t dropped_packets;
	/** KISS frames that failed to decode. */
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

/**
 * @brief Called once for each interface by kfsw_uart_visit().
 *
 * @param uart_info The interface; valid only during the call.
 * @param context The pointer given to kfsw_uart_visit().
 *
 * @return True to continue with the next interface, false to stop.
 */
typedef bool (*kfsw_uart_visitor_t)(const struct kfsw_uart_info *uart_info, void *context);

/** Result of kfsw_uart_test_peer(). */
struct kfsw_uart_test_result {
	/** The peer that answered. */
	uint16_t peer;
	/** The UART interface the route chose. */
	const char *interface_name;
	/** Ping round trip, in microseconds. */
	uint32_t round_trip_us;
};

/**
 * @brief Read the first CSP UART interface, for one-interface callers.
 *
 * @param[out] info Receives the interface state and counters.
 *
 * @retval 0 @p info was filled.
 * @retval -EINVAL @p info is NULL.
 */
int kfsw_uart_get_info(struct kfsw_uart_info *info);

/**
 * @brief Visit every independently configured CSP KISS/UART interface.
 *
 * @param visitor Called once per interface until it returns false. NULL does
 *                nothing.
 * @param context Passed to @p visitor unchanged.
 */
void kfsw_uart_visit(kfsw_uart_visitor_t visitor, void *context);

/**
 * @brief Ping a peer and report the KISS/UART interface the CSP route chose.
 *
 * @param peer CSP address to ping.
 * @param timeout_ms How long to wait for the answer.
 * @param[out] test_result Receives the interface and the round trip.
 *
 * @return 0 on success, CSP_ERR_NOTSUP when the route to @p peer is not a
 *         UART or @p peer is this node and the ping would never leave it, or
 *         another negative error.
 */
int kfsw_uart_test_peer(uint16_t peer, uint32_t timeout_ms,
			struct kfsw_uart_test_result *test_result);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
