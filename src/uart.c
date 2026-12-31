#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <csp/csp.h>
#include <csp/csp_id.h>
#include <csp/csp_iflist.h>
#include <csp/drivers/usart.h>
#include <csp/interfaces/csp_if_kiss.h>

#include <kfsw/comms/csp.h>
#include <kfsw/comms/uart.h>
#include <kfsw/platform/time.h>

#include "route_name.h"
#include "uart_internal.h"
#include "uart_link.h"
#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
#include "uart_irq.h"
#else
#define KFSW_UART_IRQ_RX_CHUNK_SIZE 32U
#endif

#define KFSW_CSP_KISS_UARTS_COMPAT kfsw_csp_kiss_uarts
#define KFSW_UART_LINK_TX_CHUNK 16

#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
#define KFSW_UART_FORWARD_MAX (2U * CONFIG_KFSW_CSP_UART_RX_BATCH_SIZE)
#else
#define KFSW_UART_FORWARD_MAX (2U * CONFIG_CSP_UART_RX_BUFFER_LENGTH)
#endif

/* The legacy interrupt RX path feeds libcsp directly and skips the link discriminator. */
#define KFSW_UART_DISCRIMINATOR                                                                    \
	(!IS_ENABLED(CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN) ||                                     \
	 IS_ENABLED(CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT))

struct kfsw_uart_config {
	const struct device *device;
	const char *interface_name;
	struct uart_config serial;
	uint16_t address;
	uint16_t prefix_length;
};

struct kfsw_uart_context {
	const struct kfsw_uart_config *config;
	csp_iface_t *interface;
	bool receiver_opened;
	atomic_t tx_owner;
	atomic_t poll_rejected;
	struct k_mutex csp_tx_lock;
	bool caller_active;
	struct k_spinlock link_lock;
	struct k_sem link_done;
	struct k_timer link_retry;
	struct k_work_delayable link_work;
#if KFSW_UART_DISCRIMINATOR
	struct kfsw_uart_kiss_parser rx_parser;
	uint8_t forward[KFSW_UART_FORWARD_MAX];
#endif
	struct kfsw_uart_link_engine engine;
	uint8_t wire[KFSW_UART_LINK_WIRE_MAX];
	size_t wire_len;
	size_t wire_off;
	int64_t wire_deadline_ms;
	bool wire_active;
	bool timer_live;
	bool software_tx_callback;
	uint32_t base_tx;
	uint32_t base_rx;
	uint32_t base_tx_errors;
	uint32_t base_rx_errors;
	uint32_t base_dropped;
	uint32_t base_frame;
#if CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
	csp_iface_t interrupt_interface;
	csp_kiss_interface_data_t kiss_data;
#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
	struct kfsw_uart_irq transport;
#endif
#else
	csp_iface_t kiss_iface;
	csp_kiss_interface_data_t kiss_data;
	const struct device *usart_fd;
#endif
};

#define KFSW_UART_NODE(child_id) DT_PHANDLE(child_id, uart)
#define KFSW_UART_SERIAL_CONFIG(node_id)                                                           \
	{                                                                                          \
		.baudrate = DT_PROP(node_id, current_speed),                                       \
		.parity = DT_ENUM_IDX(node_id, parity),                                            \
		.stop_bits = DT_ENUM_IDX(node_id, stop_bits),                                      \
		.data_bits = DT_PROP(node_id, data_bits) - 5,                                      \
		.flow_ctrl = DT_PROP(node_id, hw_flow_control) ? UART_CFG_FLOW_CTRL_RTS_CTS        \
							       : UART_CFG_FLOW_CTRL_NONE,          \
	}

#if DT_HAS_COMPAT_STATUS_OKAY(KFSW_CSP_KISS_UARTS_COMPAT)

#define KFSW_CSP_UARTS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(KFSW_CSP_KISS_UARTS_COMPAT)
#define KFSW_UART_ASSERT_CHILD(child_id)                                                           \
	BUILD_ASSERT(DT_NODE_HAS_STATUS(KFSW_UART_NODE(child_id), okay),                           \
		     "each K-FSW CSP KISS UART must be enabled");                                  \
	BUILD_ASSERT(DT_NODE_HAS_PROP(KFSW_UART_NODE(child_id), current_speed),                    \
		     "each K-FSW CSP KISS UART must define current-speed");                        \
	BUILD_ASSERT(sizeof(DT_PROP(child_id, interface_name)) <= CSP_IFLIST_NAME_MAX,             \
		     "CSP interface names must contain at most nine route-safe characters");

DT_FOREACH_CHILD_STATUS_OKAY(KFSW_CSP_UARTS_NODE, KFSW_UART_ASSERT_CHILD)

#define KFSW_UART_CONFIG_ENTRY(child_id)                                                           \
	{                                                                                          \
		.device = DEVICE_DT_GET(KFSW_UART_NODE(child_id)),                                 \
		.interface_name = DT_PROP(child_id, interface_name),                               \
		.serial = KFSW_UART_SERIAL_CONFIG(KFSW_UART_NODE(child_id)),                       \
		.address = DT_PROP_OR(child_id, address, CONFIG_KFSW_CSP_ADDRESS),                 \
		.prefix_length = DT_PROP(child_id, prefix_length),                                 \
	}

static const struct kfsw_uart_config uart_configs[] = {
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(KFSW_CSP_UARTS_NODE, KFSW_UART_CONFIG_ENTRY, (, ))};

BUILD_ASSERT(ARRAY_SIZE(uart_configs) > 0,
	     "a kfsw,csp-kiss-uarts node must have at least one enabled child");

#else

#define KFSW_CSP_UART_NODE DT_CHOSEN(kfsw_csp_uart)

BUILD_ASSERT(DT_HAS_CHOSEN(kfsw_csp_uart),
	     "KFSW_CSP_KISS_UART requires a kfsw,csp-uart chosen node or "
	     "kfsw,csp-kiss-uarts container");
BUILD_ASSERT(DT_NODE_HAS_STATUS(KFSW_CSP_UART_NODE, okay),
	     "the chosen K-FSW CSP UART must be enabled");
BUILD_ASSERT(DT_NODE_HAS_PROP(KFSW_CSP_UART_NODE, current_speed),
	     "the chosen K-FSW CSP UART must define current-speed");

static const struct kfsw_uart_config uart_configs[] = {
	{
		.device = DEVICE_DT_GET(KFSW_CSP_UART_NODE),
		.interface_name = "KISS",
		.serial = KFSW_UART_SERIAL_CONFIG(KFSW_CSP_UART_NODE),
		.address = CONFIG_KFSW_CSP_ADDRESS,
		.prefix_length = 0,
	},
};

#endif

#if !CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
BUILD_ASSERT(CONFIG_CSP_UART_RX_THREAD_NUM >= ARRAY_SIZE(uart_configs),
	     "CONFIG_CSP_UART_RX_THREAD_NUM must cover every polling KISS/UART interface");
#endif

static struct kfsw_uart_context uart_contexts[ARRAY_SIZE(uart_configs)];
static bool opened;
static int open_result;
static uint8_t open_count;

/* Mistakes in the configuration. They refuse every link before one is open. */
static int preflight(void)
{
#if CONFIG_KFSW_CSP_UART_CODEC
	bool codec_link = false;
#endif

	for (size_t i = 0U; i < ARRAY_SIZE(uart_configs); ++i) {
		const struct kfsw_uart_config *config = &uart_configs[i];
		const size_t length = route_name_length(config->interface_name);

		if (length == 0U || config->interface_name[length] != '\0' ||
		    config->address > csp_id_get_max_nodeid() ||
		    config->prefix_length > csp_id_get_host_bits() ||
		    csp_iflist_get_by_name(config->interface_name) != NULL) {
			return CSP_ERR_INVAL;
		}

		for (size_t earlier = 0U; earlier < i; ++earlier) {
			if (strcmp(config->interface_name, uart_configs[earlier].interface_name) ==
				    0 ||
			    config->device == uart_configs[earlier].device) {
				return CSP_ERR_INVAL;
			}
		}
#if CONFIG_KFSW_CSP_UART_CODEC
		codec_link |= kfsw_uart_codec_selects(config->interface_name);
#endif
	}

#if CONFIG_KFSW_CSP_UART_CODEC
	/* The link that should be protected would carry plain packets. */
	if (!codec_link) {
		return -ENODEV;
	}
#endif
	return CSP_ERR_NONE;
}

static int configure_device(const struct kfsw_uart_config *config)
{
	/*
	 * Native PTYs return ENOSYS; baud and framing are set by the host bridge.
	 */
	int result;

	if (!device_is_ready(config->device)) {
		return CSP_ERR_DRIVER;
	}
	result = uart_configure(config->device, &config->serial);

	if (result != 0 && result != -ENOSYS) {
		return CSP_ERR_DRIVER;
	}

	return CSP_ERR_NONE;
}

#if KFSW_UART_DISCRIMINATOR
static void kfsw_uart_ingest(struct kfsw_uart_context *context, const uint8_t *data, size_t length,
			     int hw_error, int *task_woken);
#endif
#if CONFIG_KFSW_CSP_UART_LINK_TEST
static bool kfsw_uart_link_service(void *user);
#endif
#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
static void kfsw_uart_irq_rx(void *user, const uint8_t *data, size_t length, int hw_error);
#endif
#if !CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
static int owned_kiss_tx(csp_iface_t *iface, uint16_t via, csp_packet_t *packet, int from_me);
#endif
static void kfsw_uart_link_prepare(struct kfsw_uart_context *context);
#if !CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
static int polling_byte_tx(void *driver_data, const uint8_t *data, size_t data_length);
static void polling_rx(void *user_data, uint8_t *buf, size_t len, void *pxTaskWoken);
#if CONFIG_KFSW_CSP_UART_LINK_TEST
static void polling_uart_irq(const struct device *dev, void *user_data);
#endif
#endif

#if CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
#if !CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
/* Before B042: polled TX in the caller, RX fed to the KISS decoder in the ISR. */
static int interrupt_tx(void *driver_data, const uint8_t *data, size_t data_length)
{
	struct kfsw_uart_context *context = driver_data;

	for (size_t i = 0U; i < data_length; ++i) {
		uart_poll_out(context->config->device, data[i]);
	}

	return CSP_ERR_NONE;
}

static void interrupt_rx(const struct device *device, void *user_data)
{
	struct kfsw_uart_context *context = user_data;
	uint8_t data[KFSW_UART_IRQ_RX_CHUNK_SIZE];
	int task_woken = 0;
	int received;

	if (!uart_irq_update(device)) {
		return;
	}

	if (uart_err_check(device) > 0) {
		context->interrupt_interface.rx_error++;
	}

	if (!uart_irq_rx_ready(device)) {
		return;
	}

	do {
		received = uart_fifo_read(device, data, sizeof(data));
		if (received > 0) {
			csp_kiss_rx(&context->interrupt_interface, data, (size_t)received,
				    &task_woken);
		}
	} while (received > 0);
}
#endif

static int open_interrupt(struct kfsw_uart_context *context)
{
	int result;

	context->interrupt_interface.name = context->config->interface_name;
	context->interrupt_interface.addr = context->config->address;
	context->interrupt_interface.netmask = context->config->prefix_length;
	context->interrupt_interface.interface_data = &context->kiss_data;

#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
	result = kfsw_uart_irq_open(&context->transport, context->config->device,
				    &context->interrupt_interface);
	if (result != 0) {
		return CSP_ERR_DRIVER;
	}

	csp_iflist_add(&context->interrupt_interface);
	context->interface = &context->interrupt_interface;
	context->transport.tx_owner = &context->tx_owner;
#if CONFIG_KFSW_CSP_UART_LINK_TEST
	context->transport.link_tx_isr = kfsw_uart_link_service;
#endif
	context->transport.link_user = context;
	context->transport.on_rx = kfsw_uart_irq_rx;
#else
	context->interrupt_interface.driver_data = context;
	context->kiss_data.tx_func = interrupt_tx;

	result = uart_irq_callback_user_data_set(context->config->device, interrupt_rx, context);
	if (result != 0) {
		return CSP_ERR_DRIVER;
	}

	result = csp_kiss_add_interface(&context->interrupt_interface);
	if (result != CSP_ERR_NONE) {
		return result;
	}
#endif
	context->interface = &context->interrupt_interface;
	uart_irq_err_enable(context->config->device);
	uart_irq_rx_enable(context->config->device);
	return CSP_ERR_NONE;
}
#endif

static int open_context(struct kfsw_uart_context *context)
{
	kfsw_uart_link_prepare(context);
#if CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
	return open_interrupt(context);
#else
	const csp_usart_conf_t usart_config = {
		.device = context->config->device->name,
		.baudrate = context->config->serial.baudrate,
		.databits = context->config->serial.data_bits + 5,
		.stopbits = context->config->serial.stop_bits == UART_CFG_STOP_BITS_2 ? 2 : 1,
		.paritysetting = context->config->serial.parity,
	};
	int result;

	context->kiss_iface.name = context->config->interface_name;
	context->kiss_iface.addr = context->config->address;
	context->kiss_iface.netmask = context->config->prefix_length;
	context->kiss_iface.interface_data = &context->kiss_data;
	context->kiss_iface.driver_data = context;
	context->kiss_data.tx_func = polling_byte_tx;
	result = csp_kiss_add_interface(&context->kiss_iface);
	if (result != CSP_ERR_NONE) {
		return result;
	}
	context->kiss_iface.nexthop = owned_kiss_tx;
	context->interface = &context->kiss_iface;
	result = csp_usart_open(&usart_config, polling_rx, context, &context->usart_fd);
	if (result != CSP_ERR_NONE) {
		return result;
	}
#if IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST)
	result =
		uart_irq_callback_user_data_set(context->config->device, polling_uart_irq, context);
	if (result != 0) {
		return CSP_ERR_DRIVER;
	}
#endif
	return CSP_ERR_NONE;
#endif
}

static int open_link(struct kfsw_uart_context *context)
{
	int result = configure_device(context->config);

	if (result == CSP_ERR_NONE) {
		result = open_context(context);
	}
#if CONFIG_KFSW_CSP_UART_CODEC
	if (result == CSP_ERR_NONE) {
		result = kfsw_uart_codec_attach(context->interface);
	}
#endif
	if (result != CSP_ERR_NONE) {
		/* No route may use this link. A receiver that did open finds no
		 * interface and discards its bytes. */
		csp_iflist_remove(context->interface);
		context->interface = NULL;
		return result;
	}
	context->receiver_opened = true;
	return CSP_ERR_NONE;
}

int kfsw_uart_open_all(uint8_t *open_links, uint8_t *failed_links)
{
	/* The USART driver cannot close a context, so nothing is opened twice. */
	if (!opened) {
		opened = true;
		open_result = preflight();
		if (open_result == CSP_ERR_NONE) {
			for (size_t i = 0U; i < ARRAY_SIZE(uart_configs); ++i) {
				uart_contexts[i].config = &uart_configs[i];
				const int result = open_link(&uart_contexts[i]);

				if (result == CSP_ERR_NONE) {
					open_count++;
				} else if (open_result == CSP_ERR_NONE) {
					open_result = result;
				}
			}
		}
	}
	*open_links = open_count;
	*failed_links = (uint8_t)(ARRAY_SIZE(uart_configs) - open_count);
	return open_result;
}

static void get_info_at(size_t index, struct kfsw_uart_info *info)
{
	const struct kfsw_uart_config *config = &uart_configs[index];
	csp_iface_t *interface = uart_contexts[index].interface;

	memset(info, 0, sizeof(*info));
	info->device_name = config->device->name;
	info->baudrate = config->serial.baudrate;
	info->ready = device_is_ready(config->device) && interface != NULL;
	info->interface_started = interface != NULL;
	info->receiver_opened = uart_contexts[index].receiver_opened;
#if !CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
	if (info->receiver_opened) {
		info->rx_passes = csp_usart_rx_passes(config->device);
	}
#endif
	info->interface_name = interface != NULL ? interface->name : config->interface_name;
	info->node = config->address;
	info->prefix_length = config->prefix_length;

	if (interface != NULL) {
		info->tx_packets = interface->tx;
		info->rx_packets = interface->rx;
		info->tx_errors = interface->tx_error;
		info->rx_errors = interface->rx_error;
		info->dropped_packets = interface->drop;
		info->frame_errors = interface->frame;
#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
		struct kfsw_uart_irq *transport = &uart_contexts[index].transport;

		info->tx_admitted = (uint32_t)atomic_get(&transport->admitted);
		info->tx_completed = (uint32_t)atomic_get(&transport->completed);
		info->tx_rejected = (uint32_t)atomic_get(&transport->rejected);
		info->tx_failed = (uint32_t)atomic_get(&transport->failed);
		info->tx_last_error = (int32_t)atomic_get(&transport->last_error);
		info->tx_errors += info->tx_failed;
		info->rx_errors += (uint32_t)atomic_get(&transport->rx_errors);
		info->rx_passes = (uint32_t)atomic_get(&transport->rx_batches);
		info->rx_last_error = (int32_t)atomic_get(&transport->rx_last_error);
		info->rx_irq_max_us = (uint32_t)atomic_get(&transport->rx_irq_max_us);
		info->rx_irq_over_budget = (uint32_t)atomic_get(&transport->rx_irq_over_budget);
#endif
	}
	info->tx_rejected += (uint32_t)atomic_get(&uart_contexts[index].poll_rejected);
	{
		struct kfsw_uart_context *context = &uart_contexts[index];
		k_spinlock_key_t key = k_spin_lock(&context->link_lock);

		info->raw_rx_bytes = context->engine.raw_rx;
		info->hw_framing = context->engine.hw_framing;
		info->hw_parity = context->engine.hw_parity;
		info->hw_overrun = context->engine.hw_overrun;
		info->hw_errors_available = context->engine.hw_errors_available;
		info->link_attempts = context->engine.attempts;
		info->link_passes = context->engine.passes;
		info->link_failures = context->engine.failures;
		info->link_malformed = context->engine.malformed;
		info->link_drops = context->engine.drops;
		k_spin_unlock(&context->link_lock, key);
	}
}

int kfsw_uart_get_info(struct kfsw_uart_info *info)
{
	if (info == NULL) {
		return -EINVAL;
	}
	get_info_at(0U, info);
	return 0;
}

void kfsw_uart_visit(kfsw_uart_visitor_t visitor, void *context)
{
	if (visitor == NULL) {
		return;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(uart_configs); ++i) {
		struct kfsw_uart_info info;

		get_info_at(i, &info);
		if (!visitor(&info, context)) {
			break;
		}
	}
}

static bool settings_supported(const struct uart_config *serial)
{
	return serial->baudrate >= KFSW_UART_LINK_MIN_BAUD &&
	       serial->parity == UART_CFG_PARITY_NONE &&
	       serial->stop_bits == UART_CFG_STOP_BITS_1 &&
	       serial->data_bits == UART_CFG_DATA_BITS_8 &&
	       serial->flow_ctrl == UART_CFG_FLOW_CTRL_NONE;
}

static uint64_t link_token(void)
{
	static atomic_t state;
	atomic_val_t previous;
	uint32_t value;

	do {
		previous = atomic_get(&state);
		value = (uint32_t)previous;
		if (value == 0U) {
			value = k_cycle_get_32() ^ (uint32_t)kfsw_time_monotonic_ms() ^ 0xA5A5A5A5U;
			if (value == 0U) {
				value = 0x6D2B79F5U;
			}
		}
		value ^= value << 13;
		value ^= value >> 17;
		value ^= value << 5;
	} while (!atomic_cas(&state, previous, (atomic_val_t)value));
	return ((uint64_t)k_cycle_get_32() << 32) | value;
}

static void publish_result(struct kfsw_uart_context *context, struct kfsw_uart_test_result *out)
{
	csp_iface_t *iface = context->interface;

	*out = context->engine.result;
	out->interface_name = context->config->interface_name;
	out->device_name = context->config->device->name;
	out->configuration_source = "devicetree";
	if (out->reason == NULL) {
		out->reason = "";
	}
#if defined(CONFIG_ARCH_POSIX)
	out->evidence = "software";
	out->baud_verification = "configured-only";
#else
	out->evidence = "physical";
	out->baud_verification = "nominal";
#endif
	if (iface != NULL) {
		out->delta_tx_packets = iface->tx - context->base_tx;
		out->delta_rx_packets = iface->rx - context->base_rx;
		out->delta_tx_errors = iface->tx_error - context->base_tx_errors;
		out->delta_rx_errors = iface->rx_error - context->base_rx_errors;
		out->delta_dropped_packets = iface->drop - context->base_dropped;
		out->delta_frame_errors = iface->frame - context->base_frame;
	}
}

static void refuse_result(struct kfsw_uart_test_result *out, int error, const char *reason)
{
	memset(out, 0, sizeof(*out));
	out->error = error;
	out->verdict = KFSW_UART_TEST_NONE;
	out->cause = KFSW_UART_TEST_CAUSE_DEFINITIVE;
	out->reason = reason;
	out->configuration_source = "devicetree";
#if defined(CONFIG_ARCH_POSIX)
	out->evidence = "software";
	out->baud_verification = "configured-only";
#else
	out->evidence = "physical";
	out->baud_verification = "nominal";
#endif
}

static void release_link_owner(struct kfsw_uart_context *context)
{
	if (atomic_get(&context->tx_owner) != KFSW_UART_TX_LINK) {
		return;
	}
	context->wire_active = false;
	if (IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST)) {
		uart_irq_tx_disable(context->config->device);
	}
	if (context->engine.quarantine || context->wire_off < context->wire_len) {
		context->engine.quarantine = true;
		(void)atomic_cas(&context->tx_owner, KFSW_UART_TX_LINK, KFSW_UART_TX_QUARANTINE);
	} else {
		(void)atomic_cas(&context->tx_owner, KFSW_UART_TX_LINK, KFSW_UART_TX_FREE);
	}
}

static void try_clear_quarantine(struct kfsw_uart_context *context)
{
	if (!IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST) ||
	    atomic_get(&context->tx_owner) != KFSW_UART_TX_QUARANTINE) {
		return;
	}
	/* Request one idle check. A synchronous callback may take link_lock. */
	uart_irq_tx_enable(context->config->device);
}

static void arm_link_tx(struct kfsw_uart_context *context)
{
	if (!IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST)) {
		return;
	}
	k_spinlock_key_t key = k_spin_lock(&context->link_lock);
	bool arm = atomic_get(&context->tx_owner) == KFSW_UART_TX_LINK && context->wire_active;

	if (arm) {
		context->timer_live = true;
		k_timer_start(&context->link_retry, K_MSEC(1), K_NO_WAIT);
	}
	k_spin_unlock(&context->link_lock, key);
	if (arm) {
		uart_irq_tx_enable(context->config->device);
	}
}

#if CONFIG_KFSW_CSP_UART_LINK_TEST
static bool kfsw_uart_link_service(void *user)
{
	struct kfsw_uart_context *context = user;
	const struct device *device = context->config->device;
	k_spinlock_key_t key;
	bool give = false;
	bool was_finished;
	bool retry = false;
	int64_t now;
	int error = 0;
	bool complete = false;

	key = k_spin_lock(&context->link_lock);
	if (atomic_get(&context->tx_owner) != KFSW_UART_TX_LINK) {
		k_spin_unlock(&context->link_lock, key);
		return false;
	}
	now = (int64_t)kfsw_time_monotonic_ms();
	context->software_tx_callback |= !k_is_in_isr();
	was_finished = context->engine.finished;
	if (!context->wire_active) {
		/* A late TX enable during the reply wait must stop the PL011 callback loop. */
		uart_irq_tx_disable(device);
		k_spin_unlock(&context->link_lock, key);
		return true;
	}
	if (now >= context->wire_deadline_ms) {
		uart_irq_tx_disable(device);
		context->wire_active = false;
		if (context->wire_off < context->wire_len || uart_irq_tx_complete(device) != 1) {
			error = -EIO;
		} else {
			complete = true;
		}
	} else if (context->wire_off < context->wire_len) {
		int ready = uart_irq_tx_ready(device);

		if (ready > 0) {
			size_t remain = context->wire_len - context->wire_off;
			int chunk = remain > KFSW_UART_LINK_TX_CHUNK ? KFSW_UART_LINK_TX_CHUNK
								     : (int)remain;
			int sent = uart_fifo_fill(device, &context->wire[context->wire_off], chunk);

			if (sent < 0 || sent > chunk) {
				uart_irq_tx_disable(device);
				context->wire_active = false;
				error = sent < 0 ? sent : -EIO;
			} else if (sent > 0) {
				context->wire_off += (size_t)sent;
			} else {
				uart_irq_tx_disable(device);
				retry = true;
			}
		} else {
			uart_irq_tx_disable(device);
			if (ready < 0) {
				context->wire_active = false;
				error = ready;
			} else {
				retry = true;
			}
		}
	}
	if (context->wire_active && context->wire_off >= context->wire_len) {
		int done = uart_irq_tx_complete(device);

		if (done == 1) {
			complete = true;
			context->wire_active = false;
			uart_irq_tx_disable(device);
		} else if (done < 0) {
			error = done;
			context->wire_active = false;
			uart_irq_tx_disable(device);
		} else if (context->software_tx_callback) {
			uart_irq_tx_disable(device);
			retry = true;
		}
	} else if (context->wire_active && context->software_tx_callback) {
		uart_irq_tx_disable(device);
		retry = true;
	}
	kfsw_uart_link_engine_tx_progress(&context->engine, context->wire_off, complete, error,
					  now);
	give = !was_finished && context->engine.finished;
	if (context->engine.finished || context->engine.phase == KFSW_UART_LINK_PHASE_IDLE) {
		context->timer_live = false;
		release_link_owner(context);
		retry = false;
	}
	if (give) {
		k_sem_give(&context->link_done);
	}
	k_spin_unlock(&context->link_lock, key);
	if (retry) {
		k_timer_start(&context->link_retry, K_MSEC(1), K_NO_WAIT);
	}
	return true;
}

static void link_retry(struct k_timer *timer)
{
	struct kfsw_uart_context *context =
		CONTAINER_OF(timer, struct kfsw_uart_context, link_retry);
	k_spinlock_key_t key = k_spin_lock(&context->link_lock);
	bool arm = false;
	bool give = false;
	bool was_finished = context->engine.finished;
	int64_t now = (int64_t)kfsw_time_monotonic_ms();

	if (!context->timer_live || atomic_get(&context->tx_owner) != KFSW_UART_TX_LINK) {
		k_spin_unlock(&context->link_lock, key);
		return;
	}
	kfsw_uart_link_engine_tick(&context->engine, now);
	give = !was_finished && context->engine.finished;
	if (context->engine.finished || context->engine.phase == KFSW_UART_LINK_PHASE_IDLE) {
		context->timer_live = false;
		release_link_owner(context);
	} else if (context->wire_active) {
		k_timer_start(&context->link_retry, K_MSEC(MAX(1, context->wire_deadline_ms - now)),
			      K_NO_WAIT);
		arm = true;
	}
	if (give) {
		k_sem_give(&context->link_done);
	}
	k_spin_unlock(&context->link_lock, key);
	if (arm) {
		uart_irq_tx_enable(context->config->device);
	}
}

static void link_respond(struct k_work *work)
{
	struct kfsw_uart_context *context =
		CONTAINER_OF(k_work_delayable_from_work(work), struct kfsw_uart_context, link_work);
	k_spinlock_key_t key;

	try_clear_quarantine(context);
	key = k_spin_lock(&context->link_lock);
	kfsw_uart_link_engine_tick(&context->engine, (int64_t)kfsw_time_monotonic_ms());
	if (context->engine.phase != KFSW_UART_LINK_PHASE_RESP_ARM ||
	    context->engine.tx_len == 0U) {
		k_spin_unlock(&context->link_lock, key);
		return;
	}
	if (!atomic_cas(&context->tx_owner, KFSW_UART_TX_FREE, KFSW_UART_TX_LINK)) {
		k_spin_unlock(&context->link_lock, key);
		k_work_reschedule(&context->link_work, K_MSEC(1));
		return;
	}
	kfsw_uart_link_engine_tx_committed(&context->engine, (int64_t)kfsw_time_monotonic_ms());
	memcpy(context->wire, context->engine.tx, context->engine.tx_len);
	context->wire_len = context->engine.tx_len;
	context->wire_off = 0U;
	context->wire_active = true;
	context->wire_deadline_ms = context->engine.deadline_ms;
	k_spin_unlock(&context->link_lock, key);
	arm_link_tx(context);
}

#endif

static void kfsw_uart_link_prepare(struct kfsw_uart_context *context)
{
	uint8_t flags = IS_ENABLED(CONFIG_ARCH_POSIX) ? KFSW_UART_LINK_FLAG_SOFTWARE : 0U;

	k_mutex_init(&context->csp_tx_lock);
	kfsw_uart_link_engine_init(&context->engine, context->config->serial.baudrate, flags,
				   IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST),
				   settings_supported(&context->config->serial));
	if (KFSW_UART_DISCRIMINATOR) {
		kfsw_uart_link_note_hw(&context->engine, uart_err_check(context->config->device));
	}
#if IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST)
	k_sem_init(&context->link_done, 0, 1);
	k_timer_init(&context->link_retry, link_retry, NULL);
	k_work_init_delayable(&context->link_work, link_respond);
#endif
}

static void finish_initiator(struct kfsw_uart_context *context)
{
	if (kfsw_uart_link_initiator_open(&context->engine)) {
		kfsw_uart_link_engine_tick(&context->engine, context->engine.deadline_ms);
		context->timer_live = false;
		release_link_owner(context);
	}
}

#if KFSW_UART_DISCRIMINATOR
/* Caller holds link_lock; parser storage belongs exclusively to RX. */
static void receive_counters(struct kfsw_uart_context *context)
{
	context->engine.malformed += context->rx_parser.malformed;
	context->engine.saw_malformed |= context->rx_parser.malformed > 0U;
	context->engine.drops += context->rx_parser.dropped;
	context->engine.saw_drop |= context->rx_parser.dropped > 0U;
	context->rx_parser.malformed = 0U;
	context->rx_parser.dropped = 0U;
}

static void receive_message(const uint8_t *body, void *user)
{
	struct kfsw_uart_context *context = user;
	struct kfsw_uart_link_message message;
	k_spinlock_key_t key;
	bool was_finished;
	bool give;

	/* RX owns parsing and CRC work; only state application masks interrupts. */
	kfsw_uart_link_decode(body, context->engine.local_baud, context->engine.local_flags,
			      &message);
	key = k_spin_lock(&context->link_lock);
	was_finished = context->engine.finished;
	receive_counters(context);
	kfsw_uart_link_engine_message(&context->engine, &message,
				      (int64_t)kfsw_time_monotonic_ms());
	give = !was_finished && context->engine.finished;
	if (give && atomic_get(&context->tx_owner) == KFSW_UART_TX_LINK) {
		context->timer_live = false;
		release_link_owner(context);
	}
	if (give) {
		k_sem_give(&context->link_done);
	}
	k_spin_unlock(&context->link_lock, key);
}

static void kfsw_uart_ingest(struct kfsw_uart_context *context, const uint8_t *data, size_t length,
			     int hw_error, int *task_woken)
{
	size_t copied = 0U;
	bool kick;
	k_spinlock_key_t key = k_spin_lock(&context->link_lock);

	/* Late input belongs to the cumulative counters, not the expired probe. */
	if (kfsw_uart_link_initiator_open(&context->engine) &&
	    (int64_t)kfsw_time_monotonic_ms() >= context->engine.deadline_ms) {
		finish_initiator(context);
		k_sem_give(&context->link_done);
	}
	kfsw_uart_link_note_hw(&context->engine, hw_error);
	context->engine.raw_rx += length;
	k_spin_unlock(&context->link_lock, key);
	kfsw_uart_kiss_feed(&context->rx_parser, data, length, context->forward,
			    sizeof(context->forward), &copied, receive_message, context);
	key = k_spin_lock(&context->link_lock);
	receive_counters(context);
	kick = context->engine.tx_kick && context->engine.phase == KFSW_UART_LINK_PHASE_RESP_ARM;
	k_spin_unlock(&context->link_lock, key);
	if (copied > 0U && context->interface != NULL) {
		csp_kiss_rx(context->interface, context->forward, copied, task_woken);
	}
	if (kick && IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST)) {
		k_work_reschedule(&context->link_work, K_NO_WAIT);
	}
}
#endif

#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
static void kfsw_uart_irq_rx(void *user, const uint8_t *data, size_t length, int hw_error)
{
	kfsw_uart_ingest(user, data, length, hw_error, NULL);
}
#endif

#if !CONFIG_KFSW_CSP_UART_INTERRUPT_DRIVEN
static int owned_kiss_tx(csp_iface_t *iface, uint16_t via, csp_packet_t *packet, int from_me)
{
	struct kfsw_uart_context *context = iface->driver_data;

	int result;

	k_mutex_lock(&context->csp_tx_lock, K_FOREVER);
	try_clear_quarantine(context);
	if (!atomic_cas(&context->tx_owner, KFSW_UART_TX_FREE, KFSW_UART_TX_CSP)) {
		atomic_inc(&context->poll_rejected);
		k_mutex_unlock(&context->csp_tx_lock);
		return CSP_ERR_BUSY;
	}
	result = csp_kiss_tx(iface, via, packet, from_me);

	(void)atomic_cas(&context->tx_owner, KFSW_UART_TX_CSP, KFSW_UART_TX_FREE);
	k_mutex_unlock(&context->csp_tx_lock);
	return result;
}

static int polling_byte_tx(void *driver_data, const uint8_t *data, size_t data_length)
{
	struct kfsw_uart_context *context = driver_data;
	int wrote = csp_usart_write(context->usart_fd, data, data_length);

	return wrote == (int)data_length ? CSP_ERR_NONE : CSP_ERR_TX;
}

static void polling_rx(void *user_data, uint8_t *buf, size_t len, void *pxTaskWoken)
{
	struct kfsw_uart_context *context = user_data;

	ARG_UNUSED(pxTaskWoken);
	kfsw_uart_ingest(context, buf, len, uart_err_check(context->config->device), NULL);
}

#if CONFIG_KFSW_CSP_UART_LINK_TEST
static void polling_uart_irq(const struct device *dev, void *user_data)
{
	struct kfsw_uart_context *context = user_data;
	atomic_val_t owner;

	if (uart_irq_update(dev) <= 0) {
		return;
	}
	owner = atomic_get(&context->tx_owner);
	if (owner == KFSW_UART_TX_LINK) {
		kfsw_uart_link_service(context);
	} else {
		/* A late callback can arrive after another callback has freed TX. */
		bool idle = owner == KFSW_UART_TX_QUARANTINE && uart_irq_tx_complete(dev) == 1;

		uart_irq_tx_disable(dev);
		if (idle) {
			(void)atomic_cas(&context->tx_owner, KFSW_UART_TX_QUARANTINE,
					 KFSW_UART_TX_FREE);
		}
	}
}
#endif
#endif

static struct kfsw_uart_context *select_uart(const char *interface_name, bool *ambiguous)
{
	*ambiguous = false;
	if (interface_name == NULL || interface_name[0] == '\0') {
		if (ARRAY_SIZE(uart_contexts) != 1U) {
			*ambiguous = true;
			return NULL;
		}
		return &uart_contexts[0];
	}
	for (size_t i = 0U; i < ARRAY_SIZE(uart_contexts); ++i) {
		const char *name = uart_contexts[i].config != NULL
					   ? uart_contexts[i].config->interface_name
					   : uart_configs[i].interface_name;

		if (strcmp(name, interface_name) == 0) {
			return &uart_contexts[i];
		}
	}
	return NULL;
}

static void load_wire(struct kfsw_uart_context *context)
{
	memcpy(context->wire, context->engine.tx, context->engine.tx_len);
	context->wire_len = context->engine.tx_len;
	context->wire_off = 0U;
	context->wire_active = true;
	context->wire_deadline_ms = context->engine.deadline_ms;
	if (context->interface != NULL) {
		context->base_tx = context->interface->tx;
		context->base_rx = context->interface->rx;
		context->base_tx_errors = context->interface->tx_error;
		context->base_rx_errors = context->interface->rx_error;
		context->base_dropped = context->interface->drop;
		context->base_frame = context->interface->frame;
	}
}

int kfsw_uart_test_link(const char *interface_name, struct kfsw_uart_test_result *test_result)
{
	struct kfsw_uart_context *context;
	bool ambiguous = false;
	k_spinlock_key_t key;
	int64_t now;
	int64_t remain;
	int result;

	if (test_result == NULL) {
		return -EINVAL;
	}
	memset(test_result, 0, sizeof(*test_result));
	context = select_uart(interface_name, &ambiguous);
	if (ambiguous) {
		refuse_result(test_result, -EINVAL, "interface name required");
		return -EINVAL;
	}
	if (context == NULL) {
		refuse_result(test_result, -ENODEV, "unknown interface");
		return -ENODEV;
	}
	const struct kfsw_uart_config *config = &uart_configs[context - uart_contexts];

	if (!opened || !context->receiver_opened || context->config == NULL) {
		refuse_result(test_result, -ENODEV, "UART unavailable");
		test_result->interface_name = config->interface_name;
		test_result->device_name = config->device->name;
		test_result->local_baud = config->serial.baudrate;
		return -ENODEV;
	}
	if (!IS_ENABLED(CONFIG_KFSW_CSP_UART_LINK_TEST)) {
		refuse_result(test_result, -ENOTSUP, "link test disabled");
		test_result->interface_name = context->config->interface_name;
		test_result->device_name = context->config->device->name;
		test_result->local_baud = context->config->serial.baudrate;
		return -ENOTSUP;
	}
#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
	if (context->transport.faulted) {
		refuse_result(test_result, -EIO, "transmitter failed");
		test_result->interface_name = context->config->interface_name;
		test_result->device_name = context->config->device->name;
		return -EIO;
	}
#endif
	try_clear_quarantine(context);
	if (atomic_get(&context->tx_owner) == KFSW_UART_TX_QUARANTINE) {
		refuse_result(test_result, -EIO, "transmitter not idle");
		test_result->interface_name = context->config->interface_name;
		test_result->device_name = context->config->device->name;
		return -EIO;
	}
	key = k_spin_lock(&context->link_lock);
	if (context->caller_active || context->engine.phase != KFSW_UART_LINK_PHASE_IDLE) {
		k_spin_unlock(&context->link_lock, key);
		refuse_result(test_result, -EBUSY, "link test busy");
		return -EBUSY;
	}
	if (atomic_get(&context->tx_owner) == KFSW_UART_TX_FREE) {
		context->engine.finished = false;
	}
	if (!atomic_cas(&context->tx_owner, KFSW_UART_TX_FREE, KFSW_UART_TX_LINK)) {
		k_spin_unlock(&context->link_lock, key);
		refuse_result(test_result, -EBUSY, "transmitter busy");
		test_result->interface_name = context->config->interface_name;
		test_result->device_name = context->config->device->name;
		return -EBUSY;
	}
	k_sem_reset(&context->link_done);
	result = kfsw_uart_link_engine_begin(&context->engine, (int64_t)kfsw_time_monotonic_ms(),
					     link_token());
	if (result != 0) {
		publish_result(context, test_result);
		(void)atomic_cas(&context->tx_owner, KFSW_UART_TX_LINK, KFSW_UART_TX_FREE);
		k_spin_unlock(&context->link_lock, key);
		return result;
	}
#if CONFIG_KFSW_CSP_UART_IRQ_TRANSPORT
	atomic_clear(&context->transport.link_hw);
#endif
	context->caller_active = true;
	/* A peer can acquire the engine as soon as the reply arrives. */
	const int64_t deadline = context->engine.deadline_ms;

	load_wire(context);
	k_spin_unlock(&context->link_lock, key);
	arm_link_tx(context);
	now = (int64_t)kfsw_time_monotonic_ms();
	remain = deadline - now;
	if (remain < 0) {
		remain = 0;
	}
	(void)k_sem_take(&context->link_done, K_MSEC(remain));
	key = k_spin_lock(&context->link_lock);
	finish_initiator(context);
	publish_result(context, test_result);
	context->caller_active = false;
	result = test_result->verdict == KFSW_UART_TEST_PASS
			 ? 0
			 : (test_result->error != 0 ? test_result->error : -ETIMEDOUT);
	k_spin_unlock(&context->link_lock, key);
	return result;
}
