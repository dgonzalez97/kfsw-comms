#include <zephyr/kernel.h>

#include <endian.h>
#include <errno.h>
#include <string.h>

#include <csp/csp.h>
#if CONFIG_KFSW_CSP_HMAC
#include <csp/autoconfig.h>
#include <csp/crypto/csp_hmac.h>
#include <kfsw_csp_hmac_key.h>
/*
 * Selecting the Kconfig option is not enough on its own: libcsp is built by its
 * own CMake, and its Zephyr integration has to carry CSP_USE_HMAC across. When
 * it does not, every signed connection fails to send with "unsupported", which
 * on a radio reads as a dead link rather than a missing feature. That cost an
 * afternoon once, so the pinned revision is checked here instead.
 */
#if !CSP_USE_HMAC
#error "KFSW_CSP_HMAC needs a libcsp built with CSP_USE_HMAC; the pinned revision does not map it"
#endif
#endif
#include <csp/csp_cmp.h>
#include <csp/csp_debug.h>
#include <csp/csp_hooks.h>
#include <csp/csp_id.h>
#include <csp/csp_iflist.h>
#include <csp/csp_interface.h>
#include <csp/csp_rtable.h>
#include <csp/arch/csp_time.h>
#include <inttypes.h>
#include <csp/interfaces/csp_if_lo.h>

#include <kfsw/platform/time.h>
#include <kfsw/platform/wallclock.h>
#include <kfsw/comms/csp.h>
#include "csp_internal.h"
#include "route_name.h"
#if CONFIG_KFSW_CSP_CAN
#include <kfsw/comms/can.h>
#endif

#if CONFIG_KFSW_CSP_KISS_UART
#include "uart_internal.h"
#endif

#if CONFIG_KFSW_CSP_ZMQ
int kfsw_zmq_open(void);
#endif

/* libcsp does not mask addresses; out of range they corrupt the header. */
BUILD_ASSERT(CONFIG_KFSW_CSP_ADDRESS < KFSW_CSP_BROADCAST_ADDRESS,
	     "the local CSP address must be below the broadcast address");

/* libcsp uses a fixed buffer pool. Every routed receive, including LOOP,
 * replaces that buffer's provenance before delivery. No live entry is evicted.
 */
static struct {
	const csp_packet_t *packet;
	const char *interface;
} ingress[CSP_BUFFER_COUNT];
static struct k_spinlock ingress_lock;

void csp_input_hook(csp_iface_t *iface, csp_packet_t *packet)
{
	k_spinlock_key_t key = k_spin_lock(&ingress_lock);
	size_t free_entry = ARRAY_SIZE(ingress);

	for (size_t i = 0U; i < ARRAY_SIZE(ingress); i++) {
		if (ingress[i].packet == packet) {
			free_entry = i;
			break;
		}
		if (ingress[i].packet == NULL && free_entry == ARRAY_SIZE(ingress)) {
			free_entry = i;
		}
	}
	if (free_entry < ARRAY_SIZE(ingress)) {
		ingress[free_entry].packet = packet;
		ingress[free_entry].interface = iface->name;
	}
	k_spin_unlock(&ingress_lock, key);
	csp_print_packet(
		"INP: S %u, D %u, Dp %u, Sp %u, Pr %u, Fl 0x%02X, Sz %" PRIu16 " VIA: %s, Tms %u\n",
		packet->id.src, packet->id.dst, packet->id.dport, packet->id.sport, packet->id.pri,
		packet->id.flags, packet->length, iface->name, csp_get_ms());
}

const char *kfsw_csp_packet_ingress(const csp_packet_t *packet)
{
	const char *interface = NULL;
	k_spinlock_key_t key = k_spin_lock(&ingress_lock);

	for (size_t i = 0U; packet != NULL && i < ARRAY_SIZE(ingress); i++) {
		if (ingress[i].packet == packet) {
			interface = ingress[i].interface;
			break;
		}
	}
	k_spin_unlock(&ingress_lock, key);
	return interface;
}

static bool initialized;
static bool stack_initialized;
static bool router_running;
static uint8_t failed_links;
static uint8_t skipped_routes;
static kfsw_csp_clock_authorizer_t clock_authorizer;
K_MUTEX_DEFINE(kfsw_csp_lifecycle_lock);

/* Revision reported by csp ident until the composition sets it. */
static const char *revision = CONFIG_KFSW_CSP_REVISION;

void kfsw_csp_set_revision(const char *value)
{
	if ((value == NULL) || (value[0] == '\0')) {
		return;
	}
	k_mutex_lock(&kfsw_csp_lifecycle_lock, K_FOREVER);
	if (!initialized) {
		revision = value;
	}
	k_mutex_unlock(&kfsw_csp_lifecycle_lock);
}

/* Loopback handles traffic to this node's address before the route table. */
static void configure_loopback_address(void)
{
	csp_if_lo.addr = CONFIG_KFSW_CSP_ADDRESS;
}

/* Parse an unsigned decimal with no sign and no overflow; advance *cursor. */
static bool parse_number(const char **cursor, unsigned int limit)
{
	const char *p = *cursor;
	unsigned int result = 0U;

	if (*p < '0' || *p > '9') {
		return false;
	}
	while (*p >= '0' && *p <= '9') {
		/* Widened, so neither the multiplication nor a digit above a small
		 * limit (CSP 1's 5 host bits) can wrap past the check. */
		uint64_t next = ((uint64_t)result * 10U) + (uint64_t)(*p - '0');

		if (next > limit) {
			return false;
		}
		result = (unsigned int)next;
		p++;
	}
	*cursor = p;
	return true;
}

/*
 * Strict syntax of libcsp's CIDR table, checked before libcsp parses it. libcsp's
 * sscanf parser accepts a negative netmask, an unchecked via address and trailing
 * text after an entry; this rejects them. Entries: "addr[/mask] NAME[ via]",
 * separated by commas, single spaces between fields.
 */
int kfsw_csp_route_table_syntax_check(const char *table, size_t *entry_count)
{
	/* Restored parameters may be checked before libcsp initialization. */
	const unsigned int max_node = KFSW_CSP_BROADCAST_ADDRESS;
	const char *p = table;
	size_t entries = 0U;

	if (table == NULL ||
	    strnlen(table, KFSW_CSP_ROUTE_TABLE_MAX_LENGTH + 1U) >
		    KFSW_CSP_ROUTE_TABLE_MAX_LENGTH ||
	    table[0] == '\0') {
		return CSP_ERR_INVAL;
	}
	for (;;) {
		if (!parse_number(&p, max_node)) {
			return CSP_ERR_INVAL;
		}
		if (*p == '/') {
			p++;
			if (!parse_number(&p, KFSW_CSP_HOST_BITS)) {
				return CSP_ERR_INVAL;
			}
		}
		if (*p++ != ' ') {
			return CSP_ERR_INVAL;
		}
		const size_t name_length = route_name_length(p);

		if (name_length == 0U) {
			return CSP_ERR_INVAL;
		}
		p += name_length;
		if (*p == ' ') {
			p++;
			if (!parse_number(&p, max_node)) {
				return CSP_ERR_INVAL;
			}
		}
		entries++;
		if (*p == '\0') {
			break;
		}
		if (*p++ != ',') {
			return CSP_ERR_INVAL;
		}
	}
	/* The pinned CIDR table clamps its insertion index and loses the last slot. */
	if (entries >= CONFIG_CSP_RTABLE_SIZE) {
		return CSP_ERR_NOMEM;
	}
	if (entry_count != NULL) {
		*entry_count = entries;
	}
	return CSP_ERR_NONE;
}

static int check_route_table(const char *route_table, size_t *entry_count)
{
	size_t strict_entries;
	int strict = kfsw_csp_route_table_syntax_check(route_table, &strict_entries);

	if (strict != CSP_ERR_NONE) {
		return strict;
	}
	int entries = csp_rtable_check(route_table);

	if (entries < 0) {
		return entries;
	}
	/* Both parsers must agree on what the text holds. */
	if ((size_t)entries != strict_entries) {
		return CSP_ERR_INVAL;
	}

	if (entry_count != NULL) {
		*entry_count = (size_t)entries;
	}
	return CSP_ERR_NONE;
}

/* Copy the entries whose link is registered. Returns the number left out. The
 * table must have passed the syntax check, which also bounds its length.
 */
static uint8_t copy_usable_routes(const char *table, char *usable)
{
	uint8_t skipped = 0U;
	size_t used = 0U;

	for (;;) {
		const size_t length = strcspn(table, ",");
		const char *name = strchr(table, ' ') + 1;
		char link[CSP_IFLIST_NAME_MAX] = {0};

		memcpy(link, name, route_name_length(name));
		if (csp_iflist_get_by_name(link) == NULL) {
			skipped++;
		} else {
			if (used > 0U) {
				usable[used++] = ',';
			}
			memcpy(&usable[used], table, length);
			used += length;
		}
		if (table[length] == '\0') {
			break;
		}
		table += length + 1U;
	}
	usable[used] = '\0';
	return skipped;
}

/* Called only before the router starts. */
static int load_route_table(const char *route_table)
{
	char usable[KFSW_CSP_ROUTE_TABLE_MAX_LENGTH + 1U];
	size_t expected_entries;
	uint8_t skipped = 0U;
	int result;

	/* A name that is unknown because its link failed must not cost the other
	 * routes. With every link open it is a mistake, and refused below. */
	if (failed_links > 0U) {
		result = kfsw_csp_route_table_syntax_check(route_table, NULL);
		if (result != CSP_ERR_NONE) {
			return result;
		}
		skipped = copy_usable_routes(route_table, usable);
		if (usable[0] == '\0') {
			return CSP_ERR_DRIVER;
		}
		route_table = usable;
	}

	result = check_route_table(route_table, &expected_entries);
	if (result != CSP_ERR_NONE) {
		return result;
	}

	skipped_routes = skipped;
	csp_rtable_clear();
	result = csp_rtable_load(route_table);
	if (result < 0 || (size_t)result != expected_entries) {
		/* Clear a partially loaded table. */
		csp_rtable_clear();
		return result < 0 ? result : CSP_ERR_INVAL;
	}
	return CSP_ERR_NONE;
}

int kfsw_csp_route_table_apply(const char *route_table)
{
	int result;

	if (route_table == NULL) {
		return CSP_ERR_INVAL;
	}
	k_mutex_lock(&kfsw_csp_lifecycle_lock, K_FOREVER);
	/* libcsp readers keep pointers into the live CIDR table. */
	if (router_running) {
		result = CSP_ERR_NOTSUP;
	} else if (!initialized) {
		result = CSP_ERR_INVAL;
	} else {
		result = load_route_table(route_table);
	}
	k_mutex_unlock(&kfsw_csp_lifecycle_lock);
	return result;
}

static int configure_routes(void)
{
	const char *route_table = CONFIG_KFSW_CSP_ROUTE_TABLE;

	/* Nothing leaves the node unless the composition names the link. */
	if (route_table[0] == '\0') {
		route_table = "0/0 LOOP";
	}

	int result = load_route_table(route_table);

	if (result == CSP_ERR_DRIVER) {
		/* No compiled route is usable. The links that opened still work for
		 * their own subnets and for a stored table. */
		size_t entries = 0U;

		(void)kfsw_csp_route_table_syntax_check(route_table, &entries);
		skipped_routes = (uint8_t)entries;
		csp_rtable_clear();
		return CSP_ERR_NONE;
	}
	return result;
}

/* Open every configured link, whatever happens to the others. */
static int open_links(void)
{
	uint8_t open_count = 0U;
	int first_error = CSP_ERR_NONE;

	failed_links = 0U;
#if CONFIG_KFSW_CSP_KISS_UART
	first_error = kfsw_uart_open_all(&open_count, &failed_links);
#endif

#if CONFIG_KFSW_CSP_CAN
	if (kfsw_can_open() == 0) {
		open_count++;
	} else {
		failed_links++;
		first_error = first_error != CSP_ERR_NONE ? first_error : CSP_ERR_DRIVER;
	}
#endif

#if CONFIG_KFSW_CSP_ZMQ
	const int zmq_result = kfsw_zmq_open();

	if (zmq_result == CSP_ERR_NONE) {
		open_count++;
	} else {
		failed_links++;
		first_error = first_error != CSP_ERR_NONE ? first_error : zmq_result;
	}
#endif

	return open_count == 0U ? first_error : CSP_ERR_NONE;
}

static void kfsw_csp_router(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		(void)csp_route_work();
	}
}

BUILD_ASSERT(CONFIG_KFSW_CSP_ROUTER_PRIORITY >= K_HIGHEST_APPLICATION_THREAD_PRIO &&
		     CONFIG_KFSW_CSP_ROUTER_PRIORITY <= K_LOWEST_APPLICATION_THREAD_PRIO,
	     "KFSW_CSP_ROUTER_PRIORITY must be an application priority");
K_THREAD_DEFINE(kfsw_csp_router_thread, CONFIG_KFSW_CSP_ROUTER_STACK_SIZE, kfsw_csp_router, NULL,
		NULL, NULL, CONFIG_KFSW_CSP_ROUTER_PRIORITY, 0, SYS_FOREVER_MS);

int kfsw_csp_set_clock_authorizer(kfsw_csp_clock_authorizer_t authorizer)
{
	if (stack_initialized) {
		return -EBUSY;
	}
	clock_authorizer = authorizer;
	return 0;
}

/* A ping is answered with a ping. If both ports are service ports the answer is
 * a new request, and one packet would keep two nodes, or this node and its own
 * loopback, busy for ever. Clients always send from a higher port.
 */
static void ping_service(csp_packet_t *packet)
{
	if (packet->id.sport <= CSP_UPTIME) {
		csp_buffer_free(packet);
		return;
	}
	csp_service_handler(packet);
}

/* CMP sends unsigned seconds. The public K-FSW clock uses signed seconds. */
static bool clock_time_fits(uint32_t seconds, uint32_t nanoseconds)
{
	return seconds <= INT32_MAX && nanoseconds < NSEC_PER_SEC;
}

static bool clock_request_allowed(const csp_packet_t *packet)
{
	if (packet->length < sizeof(struct csp_cmp_clock_msg)) {
		return false;
	}
	const struct csp_cmp_clock_msg *message = (const struct csp_cmp_clock_msg *)packet->data;
	const uint32_t seconds = be32toh(message->clock.tv_sec);

	if (message->type != CSP_CMP_REQUEST ||
	    !clock_time_fits(seconds, be32toh(message->clock.tv_nsec))) {
		return false;
	}
	/* Zero seconds means a read. Only a write needs authorization. */
	return seconds == 0U || (clock_authorizer != NULL &&
				 clock_authorizer(packet->id.src, kfsw_csp_packet_ingress(packet),
						  (packet->id.flags & CSP_FHMAC) != 0U));
}

static void cmp_service(csp_packet_t *packet)
{
	if (packet->length < sizeof(struct csp_cmp_header)) {
		csp_buffer_free(packet);
		return;
	}
	const struct csp_cmp_header *header = (const struct csp_cmp_header *)packet->data;

	if (header->code == CSP_CMP_ROUTE_SET_V1 || header->code == CSP_CMP_ROUTE_SET_V2) {
		csp_buffer_free(packet);
		return;
	}
	if (header->code == CSP_CMP_CLOCK && !clock_request_allowed(packet)) {
		csp_buffer_free(packet);
		return;
	}
	csp_service_handler(packet);
}

static int initialize(void)
{
	int result;

	if (initialized) {
		return CSP_ERR_NONE;
	}

	csp_conf.hostname = CONFIG_KFSW_CSP_HOSTNAME;
	csp_conf.model = CONFIG_KFSW_CSP_MODEL;
	csp_conf.revision = revision;
	csp_conf.version = CONFIG_KFSW_CSP_VERSION;
	if (!stack_initialized) {
		csp_init();
		stack_initialized = true;
	}
#if CONFIG_KFSW_CSP_HMAC
	{
		static const uint8_t hmac_key[] = KFSW_CSP_HMAC_KEY_BYTES;

		result = csp_hmac_set_key(hmac_key, sizeof(hmac_key));
		if (result != CSP_ERR_NONE) {
			return result;
		}
	}
#endif
	/* A disagreement here corrupts every header on the wire, so it is refused
	   in the image that flies and not only in one built with assertions. The
	   caller reports it; this library does not log. */
	if (csp_id_get_max_nodeid() != KFSW_CSP_BROADCAST_ADDRESS) {
		return CSP_ERR_INVAL;
	}

	/* Open before loading routes that name these interfaces. */
	result = open_links();
	if (result != CSP_ERR_NONE) {
		return result;
	}

	configure_loopback_address();

	result = configure_routes();
	if (result != CSP_ERR_NONE) {
		return result;
	}

	result = csp_bind_callback(ping_service, CSP_PING);
	if (result != CSP_ERR_NONE) {
		return result;
	}

	/* Management port, which answers csp ident. */
	result = csp_bind_callback(cmp_service, CSP_CMP);
	if (result != CSP_ERR_NONE) {
		return result;
	}

	initialized = true;
	return CSP_ERR_NONE;
}

int kfsw_csp_init(void)
{
	int result;

	k_mutex_lock(&kfsw_csp_lifecycle_lock, K_FOREVER);
	result = initialize();
	k_mutex_unlock(&kfsw_csp_lifecycle_lock);
	return result;
}

int kfsw_csp_start(void)
{
	int result = CSP_ERR_NONE;

	k_mutex_lock(&kfsw_csp_lifecycle_lock, K_FOREVER);
	if (!initialized) {
		result = CSP_ERR_INVAL;
	} else if (!router_running) {
		router_running = true;
		k_thread_start(kfsw_csp_router_thread);
	}
	k_mutex_unlock(&kfsw_csp_lifecycle_lock);
	return result;
}

int kfsw_csp_get_info(struct kfsw_csp_info *info)
{
	if (info == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&kfsw_csp_lifecycle_lock, K_FOREVER);
	info->address = CONFIG_KFSW_CSP_ADDRESS;
	info->hostname = CONFIG_KFSW_CSP_HOSTNAME;
	info->model = CONFIG_KFSW_CSP_MODEL;
	info->revision = revision;
	info->initialized = initialized;
	info->router_running = router_running;
	info->free_buffers = initialized ? csp_buffer_remaining() : 0;
	info->libcsp = KFSW_LIBCSP_REVISION;
	info->protocol = csp_conf.version;
	info->failed_links = failed_links;
	info->skipped_routes = skipped_routes;
	k_mutex_unlock(&kfsw_csp_lifecycle_lock);
	return 0;
}

void kfsw_csp_visit_interfaces(kfsw_csp_interface_visitor_t visitor, void *context)
{
	csp_iface_t *interface;

	if (!initialized || visitor == NULL) {
		return;
	}

	for (interface = csp_iflist_get(); interface != NULL; interface = interface->next) {
		const struct kfsw_csp_interface_info info = {
			.name = interface->name,
			.address = interface->addr,
			.prefix_length = interface->netmask,
			.is_default = interface->is_default != 0,
			.tx_packets = interface->tx,
			.rx_packets = interface->rx,
			.tx_errors = interface->tx_error,
			.rx_errors = interface->rx_error,
			.dropped_packets = interface->drop,
			.auth_errors = interface->autherr,
		};

		if (!visitor(&info, context)) {
			break;
		}
	}
}

/* The shortest entry is "0 A" followed by a comma or the string terminator.
 * Bound each caller's stack even when libcsp has a larger table.
 */
#define MAX_STATIC_ROUTES MIN(CONFIG_CSP_RTABLE_SIZE, (KFSW_CSP_ROUTE_TABLE_MAX_LENGTH + 1U) / 4U)

struct route_snapshot {
	struct kfsw_csp_route_info entries[MAX_STATIC_ROUTES];
	size_t count;
};

static bool copy_route(void *context, csp_route_t *route)
{
	struct route_snapshot *snapshot = context;

	if (snapshot->count == ARRAY_SIZE(snapshot->entries)) {
		return false;
	}

	/* Interface names live with the registered interfaces across route changes. */
	snapshot->entries[snapshot->count++] = (struct kfsw_csp_route_info){
		.address = route->address,
		.prefix_length = route->netmask,
		.interface_name = route->iface->name,
		.via = route->via,
		.has_via = route->via != CSP_NO_VIA_ADDRESS,
	};
	return true;
}

void kfsw_csp_visit_routes(kfsw_csp_route_visitor_t visitor, void *context)
{
	struct route_snapshot snapshot;

	if (visitor == NULL) {
		return;
	}

	snapshot.count = 0U;
	k_mutex_lock(&kfsw_csp_lifecycle_lock, K_FOREVER);
	if (initialized) {
		csp_rtable_iterate(copy_route, &snapshot);
	}
	k_mutex_unlock(&kfsw_csp_lifecycle_lock);

	/* A visitor may block or replace the table and visit it again. */
	for (size_t i = 0U; i < snapshot.count; i++) {
		if (!visitor(&snapshot.entries[i], context)) {
			break;
		}
	}
}

int kfsw_csp_route_lookup(uint16_t address, struct kfsw_csp_route_info *info)
{
	csp_iface_t *interface;
	csp_route_t *route = NULL;
	bool default_interface = false;
	int result = 0;

	if (info == NULL || address > KFSW_CSP_BROADCAST_ADDRESS) {
		return -EINVAL;
	}
	k_mutex_lock(&kfsw_csp_lifecycle_lock, K_FOREVER);
	if (!initialized) {
		result = -ENETDOWN;
		goto out;
	}

	if (address == csp_if_lo.addr) {
		interface = &csp_if_lo;
	} else {
		interface = csp_iflist_get_by_subnet(address, NULL);
		if (interface == NULL) {
			route = csp_rtable_find_route(address);
			interface = route != NULL ? route->iface : csp_iflist_get_by_isdfl(NULL);
			default_interface = route == NULL;
		}
	}
	if (interface == NULL) {
		result = -ENOENT;
		goto out;
	}

	*info = (struct kfsw_csp_route_info){
		.address = route != NULL ? route->address : interface->addr,
		.prefix_length = route != NULL ? route->netmask : interface->netmask,
		.interface_name = interface->name,
		.via = route != NULL ? route->via : CSP_NO_VIA_ADDRESS,
		.has_via = route != NULL && route->via != CSP_NO_VIA_ADDRESS,
	};
	if (address == csp_if_lo.addr) {
		info->prefix_length = KFSW_CSP_HOST_BITS;
	} else if (default_interface) {
		info->address = 0U;
		info->prefix_length = 0U;
		info->multiple_interfaces = csp_iflist_get_by_isdfl(interface) != NULL;
	} else if (route != NULL) {
		info->multiple_interfaces = csp_rtable_search_backward(route) != NULL;
	} else {
		info->multiple_interfaces = csp_iflist_get_by_subnet(address, interface) != NULL;
	}
out:
	k_mutex_unlock(&kfsw_csp_lifecycle_lock);
	return result;
}

int kfsw_csp_route_table_check(const char *route_table, size_t *entry_count)
{
	/* Before the interfaces exist the parser can't resolve names, so report
	 * -ENETDOWN instead of an invalid table.
	 */
	if (!initialized) {
		return -ENETDOWN;
	}

	return check_route_table(route_table, entry_count);
}

void kfsw_csp_set_packet_trace(bool enabled)
{
	csp_dbg_packet_print = enabled ? 1U : 0U;
}

bool kfsw_csp_get_packet_trace(void)
{
	return csp_dbg_packet_print != 0U;
}

int kfsw_csp_set_rdp_trace(uint8_t level)
{
	if (level > 2U) {
		return -ERANGE;
	}
	csp_dbg_rdp_print = level;
	return 0;
}

uint8_t kfsw_csp_get_rdp_trace(void)
{
	return csp_dbg_rdp_print;
}

int kfsw_csp_get_counters(struct kfsw_csp_counters *counters)
{
	if (counters == NULL) {
		return -EINVAL;
	}

	counters->buffer_out = csp_dbg_buffer_out;
	counters->conn_out = csp_dbg_conn_out;
	counters->conn_overflow = csp_dbg_conn_ovf;
	counters->conn_noroute = csp_dbg_conn_noroute;
	counters->invalid_reply = csp_dbg_inval_reply;
	counters->last_error = csp_dbg_errno;
	counters->last_can_error = csp_dbg_can_errno;
	return 0;
}

void kfsw_csp_clear_counters(void)
{
	csp_dbg_buffer_out = 0U;
	csp_dbg_conn_out = 0U;
	csp_dbg_conn_ovf = 0U;
	csp_dbg_conn_noroute = 0U;
	csp_dbg_inval_reply = 0U;
	csp_dbg_errno = 0U;
	csp_dbg_can_errno = 0U;
}

const char *kfsw_csp_error_name(uint8_t code)
{
	switch (code) {
	case 0U:
		return "none";
	case CSP_DBG_ERR_CORRUPT_BUFFER:
		return "corrupt buffer";
	case CSP_DBG_ERR_MTU_EXCEEDED:
		return "MTU exceeded";
	case CSP_DBG_ERR_ALREADY_FREE:
		return "buffer already free";
	case CSP_DBG_ERR_REFCOUNT:
		return "buffer reference count";
	case CSP_DBG_ERR_INVALID_RTABLE_ENTRY:
		return "invalid route entry";
	case CSP_DBG_ERR_UNSUPPORTED:
		return "unsupported";
	case CSP_DBG_ERR_INVALID_BIND_PORT:
		return "invalid bind port";
	case CSP_DBG_ERR_PORT_ALREADY_IN_USE:
		return "port in use";
	case CSP_DBG_ERR_ALREADY_CLOSED:
		return "connection already closed";
	case CSP_DBG_ERR_INVALID_POINTER:
		return "invalid pointer";
	case CSP_DBG_ERR_CLOCK_SET_FAIL:
		return "clock set refused";
	default:
		return "unknown";
	}
}

const char *kfsw_csp_can_error_name(uint8_t code)
{
	switch (code) {
	case 0U:
		return "none";
	case CSP_DBG_CAN_ERR_FRAME_LOST:
		return "frame lost";
	case CSP_DBG_CAN_ERR_RX_OVF:
		return "receive overflow";
	case CSP_DBG_CAN_ERR_RX_OUT:
		return "no receive buffer";
	case CSP_DBG_CAN_ERR_SHORT_BEGIN:
		return "short first frame";
	case CSP_DBG_CAN_ERR_INCOMPLETE:
		return "incomplete packet";
	case CSP_DBG_CAN_ERR_UNKNOWN:
		return "unknown frame";
	default:
		return "unknown";
	}
}

/*
 * CMP peek and poke reach csp_cmp_memcpy() with an address and length taken
 * straight from the packet. libcsp's weak version is a plain memcpy, which
 * would let any node that reaches the management port read or write memory.
 * Refuse both. The handler turns the error into a dropped request. The 64-bit
 * V2 variants already fail in libcsp. This lives in csp.c so the linker always
 * pulls it in: the file defines kfsw_csp_init(), so the strong symbol is seen
 * whether or not libcsp's weak one is scanned first.
 */
int csp_cmp_memcpy(csp_memptr_t to, csp_const_memptr_t from, size_t size)
{
	ARG_UNUSED(to);
	ARG_UNUSED(from);
	ARG_UNUSED(size);
	return CSP_ERR_DRIVER;
}

#if CONFIG_KFSW_CSP_CLOCK_RTC
/*
 * RTC-backed versions of libcsp's weak clock hooks, so the time survives a
 * reset. They are in this file so the linker pulls them in.
 */
void csp_clock_get_time(csp_timestamp_t *time)
{
	int64_t seconds = 0;

	if (time == NULL) {
		return;
	}
	time->tv_nsec = 0U;
	/* Never truncate a wider RTC reading to a different date on the wire. */
	time->tv_sec = kfsw_wallclock_get(&seconds) == 0 && seconds >= 0 && seconds <= UINT32_MAX
			       ? (uint32_t)seconds
			       : 0U;
}

int csp_clock_set_time(const csp_timestamp_t *time)
{
	if (time == NULL || time->tv_nsec >= NSEC_PER_SEC) {
		return CSP_ERR_INVAL;
	}
	switch (kfsw_wallclock_set(time->tv_sec)) {
	case 0:
		return CSP_ERR_NONE;
	case -ENOTSUP:
		return CSP_ERR_NOTSUP;
	case -EINVAL:
	case -ERANGE:
		return CSP_ERR_INVAL;
	default:
		return CSP_ERR_DRIVER;
	}
}
#endif /* CONFIG_KFSW_CSP_CLOCK_RTC */

void kfsw_csp_clock_get(struct kfsw_csp_clock *clock)
{
	csp_timestamp_t now = {0};

	if (clock == NULL) {
		return;
	}
	csp_clock_get_time(&now);
	if (!clock_time_fits(now.tv_sec, now.tv_nsec)) {
		*clock = (struct kfsw_csp_clock){0};
		return;
	}
	clock->seconds = (int32_t)now.tv_sec;
	clock->nanoseconds = now.tv_nsec;
}

bool kfsw_csp_clock_is_set(const struct kfsw_csp_clock *clock)
{
	return clock != NULL && clock->seconds > 0 &&
	       clock->seconds >= CONFIG_KFSW_CSP_CLOCK_FLOOR && clock->nanoseconds < NSEC_PER_SEC;
}

int kfsw_csp_clock_set(const struct kfsw_csp_clock *clock)
{
	csp_timestamp_t value;

	if (clock == NULL || clock->seconds < 0 || clock->nanoseconds >= NSEC_PER_SEC) {
		return -EINVAL;
	}
	value.tv_sec = (uint32_t)clock->seconds;
	value.tv_nsec = clock->nanoseconds;

	switch (csp_clock_set_time(&value)) {
	case CSP_ERR_NONE:
		return 0;
	case CSP_ERR_INVAL:
		return -EINVAL;
	case CSP_ERR_NOTSUP:
		return -ENOTSUP;
	default:
		return -EIO;
	}
}

static int clock_transaction(uint16_t node, uint32_t timeout_ms, struct kfsw_csp_clock *clock,
			     bool set)
{
	struct csp_cmp_clock_msg message = {0};
	int result;

	/* libcsp does not mask a destination; out of range it goes to another node. */
	if ((clock == NULL) || (node == 0U) || (node >= KFSW_CSP_BROADCAST_ADDRESS)) {
		return -EINVAL;
	}
	if (!initialized || !router_running) {
		return -ENETDOWN;
	}

	/* Zero seconds means read only; the other node answers with its time. */
	if (set) {
		message.clock.tv_sec = htobe32((uint32_t)clock->seconds);
		message.clock.tv_nsec = htobe32(clock->nanoseconds);
	}

	result = csp_cmp_clock(node, timeout_ms, &message);
	if (result != CSP_ERR_NONE) {
		return -ETIMEDOUT;
	}

	const uint32_t seconds = be32toh(message.clock.tv_sec);
	const uint32_t nanoseconds = be32toh(message.clock.tv_nsec);

	if (message.type != CSP_CMP_REPLY || message.code != CSP_CMP_CLOCK ||
	    !clock_time_fits(seconds, nanoseconds)) {
		return -EBADMSG;
	}
	clock->seconds = (int32_t)seconds;
	clock->nanoseconds = nanoseconds;
	return 0;
}

int kfsw_csp_clock_read(uint16_t node, uint32_t timeout_ms, struct kfsw_csp_clock *clock)
{
	return clock_transaction(node, timeout_ms, clock, false);
}

int kfsw_csp_clock_write(uint16_t node, uint32_t timeout_ms, struct kfsw_csp_clock *clock)
{
	if (!kfsw_csp_clock_is_set(clock)) {
		/* Don't send an unset clock: zero means read on the wire. */
		return -EINVAL;
	}
	return clock_transaction(node, timeout_ms, clock, true);
}

int kfsw_csp_interface_stats_read(uint16_t node, const char *name, uint32_t timeout_ms,
				  struct kfsw_csp_interface_stats *stats)
{
	struct csp_cmp_if_stats_msg message = {0};
	size_t length;

	BUILD_ASSERT(KFSW_CSP_INTERFACE_NAME_SIZE == CSP_CMP_ROUTE_IFACE_LEN);
	if ((name == NULL) || (stats == NULL) || (timeout_ms == 0U) ||
	    (node >= (1UL << csp_id_get_host_bits()))) {
		return -EINVAL;
	}
	length = strnlen(name, sizeof(message.interface));
	if ((length == 0U) || (length == sizeof(message.interface))) {
		return -EINVAL;
	}
	if (!initialized || !router_running) {
		return -ENETDOWN;
	}
	memcpy(message.interface, name, length + 1U);
	if (csp_cmp_if_stats(node, timeout_ms, &message) != CSP_ERR_NONE) {
		return -ETIMEDOUT;
	}
	if ((message.type != CSP_CMP_REPLY) || (message.code != CSP_CMP_IF_STATS) ||
	    (memcmp(message.interface, name, length + 1U) != 0)) {
		return -EBADMSG;
	}

	struct kfsw_csp_interface_stats result = {
		.tx_packets = be32toh(message.tx),
		.rx_packets = be32toh(message.rx),
		.tx_errors = be32toh(message.tx_error),
		.rx_errors = be32toh(message.rx_error),
		.dropped_packets = be32toh(message.drop),
		.auth_errors = be32toh(message.autherr),
		.frame_errors = be32toh(message.frame),
		.tx_bytes = be32toh(message.txbytes),
		.rx_bytes = be32toh(message.rxbytes),
		.interrupts = be32toh(message.irq),
	};
	memcpy(result.name, name, length + 1U);
	*stats = result;
	return 0;
}

int kfsw_csp_identify(uint16_t node, uint32_t timeout_ms, struct kfsw_csp_identity *identity)
{
	const unsigned int host_bits = csp_id_get_host_bits();
	struct csp_cmp_ident_msg message = {0};
	int result;

	BUILD_ASSERT(KFSW_CSP_IDENTITY_HOSTNAME_SIZE > CSP_HOSTNAME_LEN);
	BUILD_ASSERT(KFSW_CSP_IDENTITY_MODEL_SIZE > CSP_MODEL_LEN);
	BUILD_ASSERT(KFSW_CSP_IDENTITY_REVISION_SIZE > CSP_CMP_IDENT_REV_LEN);
	BUILD_ASSERT(KFSW_CSP_IDENTITY_DATE_SIZE > CSP_CMP_IDENT_DATE_LEN);
	BUILD_ASSERT(KFSW_CSP_IDENTITY_TIME_SIZE > CSP_CMP_IDENT_TIME_LEN);

	if (!initialized || !router_running || identity == NULL || node >= (1UL << host_bits)) {
		return CSP_ERR_INVAL;
	}

	memset(identity, 0, sizeof(*identity));

	result = csp_cmp_ident(node, timeout_ms, &message);
	if (result != CSP_ERR_NONE) {
		return CSP_ERR_TIMEDOUT;
	}

	if (message.type != CSP_CMP_REPLY || message.code != CSP_CMP_IDENT) {
		return CSP_ERR_INVAL;
	}

	/* Each zeroed destination has room for a terminator after the full wire field. */
	memcpy(identity->hostname, message.hostname, sizeof(message.hostname));
	memcpy(identity->model, message.model, sizeof(message.model));
	memcpy(identity->revision, message.revision, sizeof(message.revision));
	memcpy(identity->date, message.date, sizeof(message.date));
	memcpy(identity->time, message.time, sizeof(message.time));

	return CSP_ERR_NONE;
}

int kfsw_csp_ping(uint16_t node, uint32_t timeout_ms, size_t payload_size, uint32_t *round_trip_us)
{
	const unsigned int host_bits = csp_id_get_host_bits();
	uint64_t start_us;
	int elapsed_ms;

	if (!initialized || !router_running || round_trip_us == NULL ||
	    node >= (1UL << host_bits) || payload_size > CSP_BUFFER_SIZE) {
		return CSP_ERR_INVAL;
	}

	*round_trip_us = 0;
	/* libcsp counts in system ticks, 10 ms on native_sim; time it here instead. */
	start_us = kfsw_time_monotonic_us();
	elapsed_ms = csp_ping(node, timeout_ms, (unsigned int)payload_size,
			      (CSP_O_CRC32 | KFSW_CSP_AUTHENTICATED_CONNECTION));
	if (elapsed_ms < 0) {
		return CSP_ERR_TIMEDOUT;
	}

	*round_trip_us = (uint32_t)MIN(kfsw_time_monotonic_us() - start_us, UINT32_MAX);
	return CSP_ERR_NONE;
}
