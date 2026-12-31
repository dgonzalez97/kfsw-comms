#ifndef KFSW_COMMS_CAN_H
#define KFSW_COMMS_CAN_H

/**
 * @addtogroup kfsw_comms_can
 * @{
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file
 * CSP over CAN. The controller comes from the `kfsw,csp-can` chosen node, on a
 * board or through SocketCAN on a host.
 */

/** Longest interface name libcsp's text parser accepts, plus a terminator. */
#define KFSW_CAN_INTERFACE_NAME_SIZE 10U

/** Bitrates an operator may select. Anything else is refused. */
#define KFSW_CAN_BITRATE_125K 125000U
#define KFSW_CAN_BITRATE_250K 250000U
#define KFSW_CAN_BITRATE_500K 500000U
#define KFSW_CAN_BITRATE_800K 800000U
#define KFSW_CAN_BITRATE_1M 1000000U

/** CAN configuration and interface state. */
struct kfsw_can_info {
	/** Interface name as libcsp knows it, empty when not opened. */
	char interface_name[KFSW_CAN_INTERFACE_NAME_SIZE];
	/** Bitrate in bits per second, pending before open and zero if rollback failed. */
	uint32_t bitrate;
	/** CSP address this interface answers for. */
	uint16_t address;
	/** Prefix length of the address, in bits. */
	uint8_t prefix_length;
	/** True once the controller is open and handed to libcsp. */
	bool ready;
	/**
	 * False while the controller is stopped. libcsp retries an initial start
	 * failure about once a second.
	 */
	bool started;
	/** Failed bitrate rollback. Retry before routing or restart the node. */
	bool restart_required;
	/** Wrapping idle-inclusive RX progress; freezes when the receiver stalls. */
	uint32_t rx_passes;
};

/** Outcome of a CAN link test. */
struct kfsw_can_test_result {
	/** Node that answered. */
	uint16_t peer;
	/** Round trip in microseconds. */
	uint32_t round_trip_us;
};

/**
 * @brief Open the chosen CAN controller and register it with libcsp.
 *
 * Called by the CSP lifecycle after the router exists and before it starts.
 * Returns 0 on success, a negative errno if the controller is missing or
 * refuses the configured bitrate. A controller that cannot start yet is still
 * registered and tried again; see kfsw_can_info::started.
 */
int kfsw_can_open(void);

/**
 * @brief Read the CAN configuration and interface state.
 *
 * Returns 0, or -EINVAL when @p info is NULL.
 */
int kfsw_can_get_info(struct kfsw_can_info *info);

/**
 * @brief Check whether a bitrate is supported.
 *
 * Exposed so a parameter validator can reject a bitrate before the
 * controller is opened.
 */
bool kfsw_can_bitrate_supported(uint32_t bitrate);

/**
 * @brief Apply a new bitrate, restarting the controller.
 *
 * Before open, keep the value for the next open. An unchanged bitrate succeeds
 * without restarting. The interface and its routes remain registered during
 * retiming. Router startup waits for the change. Callers using libcsp directly
 * must keep transmitters idle until the router starts.
 *
 * Returns 0 on success, -EINVAL for an unsupported bitrate, -EBUSY while the
 * router runs or libcsp retries initial startup, or the controller error. If
 * the previous bitrate cannot be restored, CAN stays stopped and
 * kfsw_can_info::restart_required is true. Other interfaces can still route.
 */
int kfsw_can_set_bitrate(uint32_t bitrate);

/**
 * @brief Ping a peer whose route leaves through the CAN interface.
 *
 * Returns CSP_ERR_INVAL for a zero or broadcast address, a missing controller
 * or result. Returns CSP_ERR_BUSY if local startup is pending or the controller
 * needs a restart, and CSP_ERR_NOTSUP for a local peer or if CAN is not the
 * sole outgoing link. The reply may take a different return path.
 */
int kfsw_can_test_peer(uint16_t peer, uint32_t timeout_ms, struct kfsw_can_test_result *result);

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* KFSW_COMMS_CAN_H */
