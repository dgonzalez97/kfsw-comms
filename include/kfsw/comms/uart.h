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
	/** Bytes observed by the UART discriminator, including non-test traffic.
	 * Unavailable on the legacy interrupt RX transport.
	 */
	uint32_t raw_rx_bytes;
	/** Hardware framing or break events. Meaningful when hw_errors_available is set. */
	uint32_t hw_framing;
	/** Hardware parity events. Meaningful when hw_errors_available is set. */
	uint32_t hw_parity;
	/** Hardware overrun events. Meaningful when hw_errors_available is set. */
	uint32_t hw_overrun;
	/** The UART driver reports framing, parity and overrun. False on legacy RX. */
	bool hw_errors_available;
	/** Local link-test attempts. */
	uint32_t link_attempts;
	/** Link tests that passed. */
	uint32_t link_passes;
	/** Link tests that failed after admission. */
	uint32_t link_failures;
	/** Malformed private control frames. */
	uint32_t link_malformed;
	/** Control frames dropped by admission or the responder rate limit. */
	uint32_t link_drops;
};

/** Verdict of one UART link test. */
enum kfsw_uart_test_verdict {
	/** No measurement completed. */
	KFSW_UART_TEST_NONE = 0,
	/** Both directions transferred this exchange at the reported configuration. */
	KFSW_UART_TEST_PASS,
	/** The far end reported a different nominal baud. */
	KFSW_UART_TEST_BAUD_MISMATCH,
	/** The receive path was unclean. The baud cause is suspected, not proven. */
	KFSW_UART_TEST_RX_CORRUPT,
	/** No returning test evidence. The cause is undetermined. */
	KFSW_UART_TEST_NO_RESPONSE,
	/** The request came back unchanged. */
	KFSW_UART_TEST_SELF_ECHO,
};

/** How firmly a link-test verdict identifies the cause. */
enum kfsw_uart_test_cause {
	/** PASS and configuration disagreement are definitive. */
	KFSW_UART_TEST_CAUSE_DEFINITIVE = 0,
	/** Local evidence suggests a cause and does not prove it. */
	KFSW_UART_TEST_CAUSE_SUSPECTED,
	/** Silence or ordinary traffic does not identify a cause. */
	KFSW_UART_TEST_CAUSE_UNDETERMINED,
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

/** Result of kfsw_uart_test_link(). Initialized on every return. */
struct kfsw_uart_test_result {
	/** CSP interface name of the selected UART. */
	const char *interface_name;
	/** Zephyr device name. */
	const char *device_name;
	/** Transaction token. Zero when the test was refused before admission. */
	uint64_t token;
	/** This endpoint's nominal baud. */
	uint32_t local_baud;
	/** Responder nominal baud. Zero when no valid response arrived. */
	uint32_t remote_baud;
	/** Where the nominal settings came from. */
	const char *configuration_source;
	/** "software" on a hosted endpoint, otherwise "physical". */
	const char *evidence;
	/** "configured-only" when the host does not enforce baud, otherwise "nominal". */
	const char *baud_verification;
	/** Classification of this attempt. */
	enum kfsw_uart_test_verdict verdict;
	/** Whether the verdict identifies the cause. */
	enum kfsw_uart_test_cause cause;
	/** Short stable reason text. */
	const char *reason;
	/** Test-frame bytes the driver accepted. */
	uint32_t tx_bytes;
	/** Raw bytes observed during the attempt. */
	uint32_t rx_bytes;
	/** Malformed control frames during the attempt. */
	uint32_t delta_malformed;
	/** Control frames dropped during the attempt. */
	uint32_t delta_drops;
	/** Hardware error counters below are reported by the driver. */
	bool hw_errors_available;
	/** Framing or break events during the attempt. */
	uint32_t delta_framing;
	/** Parity events during the attempt. */
	uint32_t delta_parity;
	/** Overrun events during the attempt. */
	uint32_t delta_overrun;
	/** CSP/KISS counter deltas over the attempt. Wrapping subtraction. */
	uint32_t delta_tx_packets;
	uint32_t delta_rx_packets;
	uint32_t delta_tx_errors;
	uint32_t delta_rx_errors;
	uint32_t delta_dropped_packets;
	uint32_t delta_frame_errors;
	/** 0 on PASS, otherwise a negative errno. */
	int error;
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
 * @brief Exchange one bounded UART link-test frame on a managed interface.
 *
 * The deadline is fixed at 1000 ms. @p interface_name NULL selects the only
 * configured UART. The call reserves that UART's transmitter for the attempt.
 *
 * @param interface_name CSP interface name, or NULL for the sole UART.
 * @param[out] test_result Receives the verdict. Initialized on every return.
 *                        On -ENODEV, interface_name is NULL for an unknown
 *                        interface and set for a configured, unavailable UART.
 *
 * @retval 0 The exchange passed.
 * @retval -EINVAL @p test_result is NULL, or more than one UART is configured
 *                 and @p interface_name was omitted.
 * @retval -ENODEV The named UART is not a managed interface, or none is open.
 * @retval -ENOTSUP The extension is disabled, the legacy interrupt RX transport
 *                  is selected, or the UART settings are outside the supported
 *                  test range.
 * @retval -EBUSY Another transmitter already owns the UART.
 * @retval -ETIMEDOUT No valid response arrived.
 * @retval -EBADMSG The response was corrupt or a self-echo.
 * @retval -ERANGE The endpoints disagree on nominal baud.
 * @retval -EIO The local transmitter failed or did not finish.
 */
int kfsw_uart_test_link(const char *interface_name, struct kfsw_uart_test_result *test_result);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
