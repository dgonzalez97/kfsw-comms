#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/can.h>

#include <csp/csp.h>
#include <csp/csp_iflist.h>
#include <csp/csp_rtable.h>
#include <csp/drivers/can_zephyr.h>

#include <kfsw/comms/can.h>
#include <kfsw/comms/csp.h>

/* No logging here: this layer is below the log service. */

#define KFSW_CAN_NODE DT_CHOSEN(kfsw_csp_can)

BUILD_ASSERT(DT_NODE_EXISTS(KFSW_CAN_NODE),
	     "KFSW_CSP_CAN requires a kfsw,csp-can chosen node naming a CAN controller");

BUILD_ASSERT(sizeof(CONFIG_KFSW_CSP_CAN_INTERFACE_NAME) <= KFSW_CAN_INTERFACE_NAME_SIZE,
	     "the CAN interface name must fit libcsp's nine-character parser limit");

/* libcsp shifts by host bits minus the prefix; a longer prefix is undefined. */
BUILD_ASSERT(CONFIG_KFSW_CSP_CAN_PREFIX_LENGTH <= KFSW_CSP_HOST_BITS,
	     "the CAN prefix length must not exceed the CSP address width");

static const struct device *const can_device = DEVICE_DT_GET(KFSW_CAN_NODE);

/* Several CFP frames, so the test covers reassembly as well as one frame. */
#define KFSW_CAN_TEST_PAYLOAD_SIZE 64U

static csp_iface_t *can_interface;
static uint32_t applied_bitrate = CONFIG_KFSW_CSP_CAN_BITRATE;

bool kfsw_can_bitrate_supported(uint32_t bitrate)
{
	switch (bitrate) {
	case KFSW_CAN_BITRATE_125K:
	case KFSW_CAN_BITRATE_250K:
	case KFSW_CAN_BITRATE_500K:
	case KFSW_CAN_BITRATE_800K:
	case KFSW_CAN_BITRATE_1M:
		return true;
	default:
		return false;
	}
}

int kfsw_can_open(void)
{
	int result;

	if (can_interface != NULL) {
		return 0;
	}
	if (!device_is_ready(can_device)) {
		return -ENODEV;
	}
	if (!kfsw_can_bitrate_supported(applied_bitrate)) {
		return -EINVAL;
	}

	/* Accept every frame; libcsp filters by the CFP header. */
	result = csp_can_open_and_add_interface(can_device, CONFIG_KFSW_CSP_CAN_INTERFACE_NAME,
						CONFIG_KFSW_CSP_ADDRESS, applied_bitrate, 0U, 0U,
						&can_interface);
	if (result != CSP_ERR_NONE) {
		can_interface = NULL;
		return -EIO;
	}

	can_interface->netmask = CONFIG_KFSW_CSP_CAN_PREFIX_LENGTH;
	return 0;
}

int kfsw_can_get_info(struct kfsw_can_info *info)
{
	if (info == NULL) {
		return -EINVAL;
	}
	memset(info, 0, sizeof(*info));
	info->bitrate = applied_bitrate;
	if (can_interface == NULL) {
		return 0;
	}
	(void)strncpy(info->interface_name, CONFIG_KFSW_CSP_CAN_INTERFACE_NAME,
		      sizeof(info->interface_name) - 1U);
	info->address = (uint16_t)CONFIG_KFSW_CSP_ADDRESS;
	info->prefix_length = (uint8_t)CONFIG_KFSW_CSP_CAN_PREFIX_LENGTH;
	info->ready = true;
	info->started = csp_can_is_started(can_interface);
	info->rx_passes = csp_can_rx_passes(can_interface);
	return 0;
}

int kfsw_can_set_bitrate(uint32_t bitrate)
{
	struct kfsw_csp_info info;
	int result;

	if (!kfsw_can_bitrate_supported(bitrate)) {
		return -EINVAL;
	}
	if (bitrate == applied_bitrate) {
		return 0;
	}
	if (can_interface == NULL) {
		/* Not open yet: keep the value for the next open. */
		applied_bitrate = bitrate;
		return 0;
	}

	(void)kfsw_csp_get_info(&info);
	if (info.router_running) {
		return -EBUSY;
	}

	result = csp_can_stop(can_interface);
	if (result != CSP_ERR_NONE) {
		return -EIO;
	}
	can_interface = NULL;

	applied_bitrate = bitrate;
	return kfsw_can_open();
}

int kfsw_can_test_peer(uint16_t peer, uint32_t timeout_ms, struct kfsw_can_test_result *result)
{
	csp_route_t *route;
	uint32_t round_trip_us;
	int outcome;

	if ((result == NULL) || (can_interface == NULL)) {
		return CSP_ERR_INVAL;
	}
	/* A packet to this node's own address is delivered locally, whatever the route. */
	route = csp_rtable_find_route(peer);
	if ((route == NULL) || (route->iface != can_interface) ||
	    (csp_iflist_get_by_addr(peer) != NULL)) {
		return CSP_ERR_NOTSUP;
	}
	outcome = kfsw_csp_ping(peer, timeout_ms, KFSW_CAN_TEST_PAYLOAD_SIZE, &round_trip_us);
	if (outcome != CSP_ERR_NONE) {
		return outcome;
	}
	result->peer = peer;
	result->round_trip_us = round_trip_us;
	return CSP_ERR_NONE;
}
