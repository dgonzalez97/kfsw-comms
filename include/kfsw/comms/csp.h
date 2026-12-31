#ifndef KFSW_COMMS_CSP_H
#define KFSW_COMMS_CSP_H

/**
 * @addtogroup kfsw_comms_csp
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct csp_packet_s;
struct csp_socket_s;
/**
 * Actual ingress of a received packet, valid until the caller frees it.
 * Call only for packets returned by csp_read/csp_recvfrom, after CSP security
 * checks. Returns NULL when unknown. Never resolves the reverse route.
 */
const char *kfsw_csp_packet_ingress(const struct csp_packet_s *packet);

/**
 * @brief Print every packet the router receives and every packet this node sends.
 *
 * Each line has the source and destination node and port, priority, flags and
 * size. Off by default.
 *
 * @param enabled True to trace, false to stop.
 */
void kfsw_csp_set_packet_trace(bool enabled);

/** Whether packet tracing is currently on. */
bool kfsw_csp_get_packet_trace(void);

/**
 * @brief How much the reliable transport explains itself.
 *
 * RDP is where a transfer stalls without saying why, so the detail is a dial
 * rather than a switch: 0 says nothing, 1 reports the errors, 2 adds the
 * protocol exchange, which is a line per segment and only worth it for one
 * pass. Off by default, and not persisted: a reset returns to quiet.
 *
 * @retval 0 Applied.
 * @retval -ERANGE Above 2.
 */
int kfsw_csp_set_rdp_trace(uint8_t level);

/** The level the reliable transport is tracing at. */
uint8_t kfsw_csp_get_rdp_trace(void);

/** Local CSP identity and router state. */
struct kfsw_csp_info {
	uint16_t address;     /**< This node's CSP address. */
	const char *hostname; /**< Name reported to a remote identity request. */
	const char *model;    /**< Hardware or composition this image was built for. */
	const char *revision; /**< Image revision. */
	bool initialized;     /**< libcsp and its interfaces are up. */
	bool router_running;  /**< The router thread is started and forwarding. */
	size_t free_buffers;  /**< Free packet buffers. */
	const char *libcsp;   /**< libcsp tag, from git describe of the pinned fork. */
	uint8_t protocol;     /**< CSP protocol version on the wire, 1 or 2. */
	uint8_t failed_links; /**< Configured links that did not open. */
	/** Entries left out of the loaded route table because their link did not open. */
	uint8_t skipped_routes;
};

/**
 * Connection options for traffic this node originates. Signing is the whole of
 * phase one: a peer that holds the key can tell this node's traffic apart from
 * anybody else's. Unsigned traffic is refused only with
 * CONFIG_KFSW_CSP_HMAC_REQUIRE.
 */
#if CONFIG_KFSW_CSP_HMAC
#define KFSW_CSP_AUTHENTICATED_CONNECTION CSP_O_HMAC
#else
#define KFSW_CSP_AUTHENTICATED_CONNECTION 0U
#endif

/**
 * Socket options for a service that changes state: commanding, remote
 * execution, file transfer and firmware upload. Empty unless this image was
 * built to require authentication, so the policy lives here and not spelled
 * out in each service.
 */
#if CONFIG_KFSW_CSP_HMAC_REQUIRE
/* Socket options do not reach callbacks. PARAM checks for a verified payload
 * in its callback. The CSP header, including the source node, is outside the tag.
 */
#define KFSW_CSP_AUTHENTICATED_SOCKET CSP_SO_HMACREQ
#else
#define KFSW_CSP_AUTHENTICATED_SOCKET 0U
#endif

/** Interface configuration and counters since boot. */
struct kfsw_csp_interface_info {
	const char *name;         /**< Interface name, as a route table refers to it. */
	uint16_t address;         /**< Address this node answers to on this link. */
	uint16_t prefix_length;   /**< Bits of the address that must match, over
				     KFSW_CSP_HOST_BITS-bit node IDs. */
	bool is_default;          /**< Used for addresses no other route matches. */
	uint32_t tx_packets;      /**< Packets handed to the driver. */
	uint32_t rx_packets;      /**< Packets assembled from the driver. */
	uint32_t tx_errors;       /**< Sends the driver refused. */
	uint32_t rx_errors;       /**< Frames that arrived malformed or too large. */
	uint32_t dropped_packets; /**< Packets dropped for lack of a buffer or a route. */
	/**
	 * Packets refused by authentication on this link: a tag that did not
	 * verify, or none where one is required. The count is per interface
	 * because that is what it describes, a link somebody is talking on
	 * with the wrong key or no key at all.
	 */
	uint32_t auth_errors;
};

/**
 * libcsp error counters. These wrap at 255 and are updated without locking;
 * readings may be inconsistent during traffic.
 */
struct kfsw_csp_counters {
	uint8_t buffer_out;     /**< Times no packet buffer was free. */
	uint8_t conn_out;       /**< Times no connection slot was free. */
	uint8_t conn_overflow;  /**< Packets dropped by a full connection queue. */
	uint8_t conn_noroute;   /**< Packets dropped with no route to the destination. */
	uint8_t invalid_reply;  /**< Replies that matched no open connection. */
	uint8_t last_error;     /**< Code of the last libcsp error. */
	uint8_t last_can_error; /**< Code of the last CAN framing error. */
};

/** One entry of the static routing table. */
struct kfsw_csp_route_info {
	uint16_t address;           /**< Destination this entry matches. */
	uint16_t prefix_length;     /**< Bits of it that must match; 0 is the default route. */
	const char *interface_name; /**< Link the packet leaves by. */
	uint16_t via;               /**< Link-layer next hop, meaningful only when has_via. */
	bool has_via;               /**< The entry has a next hop. */
	/** True when lookup finds more than one outgoing link for this address.
	 * Static route visitors report individual entries and leave this false.
	 */
	bool multiple_interfaces;
};

typedef bool (*kfsw_csp_interface_visitor_t)(const struct kfsw_csp_interface_info *interface_info,
					     void *context);

typedef bool (*kfsw_csp_route_visitor_t)(const struct kfsw_csp_route_info *route_info,
					 void *context);

/**
 * Width of a CSP node address in the protocol version this image is built
 * for: 5 bits in CSP 1, 14 in CSP 2.
 *
 * libcsp reports CSP 2 limits until kfsw_csp_init() has run. Code that checks
 * an address before then, or without CSP composed, uses these constants.
 */
#if defined(CONFIG_KFSW_CSP_VERSION_1)
#define KFSW_CSP_HOST_BITS 5U
#else
#define KFSW_CSP_HOST_BITS 14U
#endif

/**
 * Highest CSP address, which is broadcast: 31 in CSP 1, 16383 in CSP 2.
 * Unicast nodes are 1 to KFSW_CSP_BROADCAST_ADDRESS - 1.
 */
#define KFSW_CSP_BROADCAST_ADDRESS ((1U << KFSW_CSP_HOST_BITS) - 1U)

/** Maximum route-table string length accepted by the pinned libcsp parser. */
#define KFSW_CSP_ROUTE_TABLE_MAX_LENGTH 99U

/**
 * Framing the encrypted UHF link adds inside one CSP buffer: a 12-byte header,
 * a 16-byte tag and a 4-byte checksum.
 */
#define KFSW_CSP_SECURE_OVERHEAD 32U

/**
 * Largest application payload that survives every K-FSW transport.
 *
 * A service that sizes a full packet checks against this and not
 * CSP_BUFFER_SIZE: the encrypted UHF link is the tightest and drops anything
 * longer without reporting it.
 */
#define KFSW_CSP_PAYLOAD_MAX (CONFIG_CSP_BUFFER_SIZE - KFSW_CSP_SECURE_OVERHEAD)

/**
 * @brief Set the revision this node reports. Call before CSP is initialised.
 */
void kfsw_csp_set_revision(const char *revision);

/** Decide whether a received CMP clock write has mission authority. */
typedef bool (*kfsw_csp_clock_authorizer_t)(uint16_t node, const char *interface,
					    bool authenticated);

/**
 * Register the CMP clock-write policy before the first kfsw_csp_init() call.
 * Without a policy all received clock writes are refused; reads stay open.
 * The callback runs on the router, after CSP security checks, and must not
 * block. The interface is the actual ingress name, or NULL when unknown. Local
 * clock setters bypass this policy. Refused CMP writes receive no reply.
 * @retval -EBUSY libcsp initialization has already begun.
 */
int kfsw_csp_set_clock_authorizer(kfsw_csp_clock_authorizer_t authorizer);

/**
 * Initialize libcsp, the configured interfaces, and static routes once.
 *
 * Every link is opened on its own. One that fails is counted in
 * kfsw_csp_info.failed_links, and the compiled routes that name it are left
 * out. The call fails only when links are configured and none opened.
 */
int kfsw_csp_init(void);

/** Start the CSP router thread. */
int kfsw_csp_start(void);

/** Copy the current local CSP identity information. Returns 0, or -EINVAL when @p info is NULL. */
int kfsw_csp_get_info(struct kfsw_csp_info *info);

/**
 * @brief Open a server port.
 *
 * Clears the socket, sets its options, listens and binds. On an error the socket
 * is closed and the call can be repeated. The caller keeps two starts of the same
 * socket apart.
 *
 * @param socket Socket to open; it must stay valid while the port is in use.
 * @param port CSP port to serve.
 * @param options CSP_SO_ socket options.
 * @retval 0 The port accepts connections.
 * @retval -EACCES CSP is not initialized or the router is not running.
 * @retval -EIO The socket could not listen.
 * @retval -EADDRINUSE The port could not be bound.
 */
int kfsw_csp_listen(struct csp_socket_s *socket, uint8_t port, uint32_t options);

/**
 * @brief Call @p visitor for each registered interface, under libcsp's lock.
 *
 * Return false from @p visitor to stop early.
 */
void kfsw_csp_visit_interfaces(kfsw_csp_interface_visitor_t visitor, void *context);

/**
 * @brief Call @p visitor for each static route. Return false to stop early.
 */
void kfsw_csp_visit_routes(kfsw_csp_route_visitor_t visitor, void *context);

/**
 * @brief Resolve an address using the router's outgoing interface precedence.
 *
 * Local loopback and connected subnets precede the longest matching static
 * prefix; default interfaces are the fallback. When several links carry the
 * same destination, returns the first connected/default interface or the last
 * matching static entry and sets the multiple_interfaces flag. This is a route observation,
 * not proof of delivery. Interface names remain owned by libcsp.
 *
 * Returns 0 on success, -ENOENT when no route or interface matches,
 * -ENETDOWN before initialization, or -EINVAL for an invalid address or NULL
 * output. Output is unchanged on failure.
 */
int kfsw_csp_route_lookup(uint16_t address, struct kfsw_csp_route_info *info);

/** Copy libcsp's error counters. Safe before initialization; they read zero. Returns 0, or -EINVAL
 * when @p counters is NULL. */
int kfsw_csp_get_counters(struct kfsw_csp_counters *counters);

/** Clear the error counters. */
void kfsw_csp_clear_counters(void);

/** Name of a @ref kfsw_csp_counters last_error code, or "unknown". */
const char *kfsw_csp_error_name(uint8_t code);

/** Name of a @ref kfsw_csp_counters last_can_error code, or "unknown". */
const char *kfsw_csp_can_error_name(uint8_t code);

/**
 * @brief Strict syntax check of a route table, without resolving interfaces.
 *
 * Unsigned decimal fields only, within this CSP version's address and netmask
 * limits; "addr[/mask] NAME[ via]" entries separated by commas; nothing else.
 *
 * @retval CSP_ERR_NONE and the entry count on success.
 * @retval CSP_ERR_INVAL for malformed text; CSP_ERR_NOMEM for too many entries.
 */
int kfsw_csp_route_table_syntax_check(const char *table, size_t *entry_count);

/**
 * @brief Check a route table without applying it.
 *
 * Returns 0 when the table is well formed, -ENETDOWN when CSP has not been
 * initialised yet and the interfaces a table names do not exist, and a libcsp
 * error otherwise.
 */
int kfsw_csp_route_table_check(const char *route_table, size_t *entry_count);

/**
 * @brief Validate and replace routes after initialization, before router start.
 *
 * @param route_table Table in libcsp's CIDR syntax.
 *
 * An unknown interface name refuses the table. After a link failed to open,
 * entries with an unknown name are left out instead, counted in
 * kfsw_csp_info.skipped_routes, and the rest are loaded.
 *
 * @retval 0 The table is loaded.
 * @retval CSP_ERR_DRIVER Every entry names a link that did not open; routes
 *         remain unchanged.
 * @retval CSP_ERR_NOTSUP The router is running; routes remain unchanged.
 * @retval CSP_ERR_INVAL CSP is not initialized or the table is invalid.
 * @return A negative libcsp error when the table is malformed, too large for
 *         CONFIG_CSP_RTABLE_SIZE, or fails to load.
 */
int kfsw_csp_route_table_apply(const char *route_table);

/**
 * Send a standard CSP ping using CRC32 and return its round-trip time, in
 * microseconds from the monotonic clock rather than in system ticks.
 */
int kfsw_csp_ping(uint16_t node, uint32_t timeout_ms, size_t payload_size, uint32_t *round_trip_us);

/** Interface names in CMP have ten characters and a terminator. */
#define KFSW_CSP_INTERFACE_NAME_SIZE 11U

/** A remote interface's counters since boot. Values can wrap at UINT32_MAX. */
struct kfsw_csp_interface_stats {
	char name[KFSW_CSP_INTERFACE_NAME_SIZE]; /**< Queried name, terminated. */
	uint32_t tx_packets;                     /**< Packets sent. */
	uint32_t rx_packets;                     /**< Packets received. */
	uint32_t tx_errors;                      /**< Transmit errors. */
	uint32_t rx_errors;                      /**< Receive errors. */
	uint32_t dropped_packets;                /**< Dropped packets. */
	uint32_t auth_errors;                    /**< Authentication errors. */
	uint32_t frame_errors;                   /**< Framing errors. */
	uint32_t tx_bytes;                       /**< Bytes sent. */
	uint32_t rx_bytes;                       /**< Bytes received. */
	uint32_t interrupts;                     /**< Driver interrupt count. */
};

/**
 * @brief Read a named interface through CSP management.
 *
 * Returns 0, -EINVAL for invalid arguments, -ENETDOWN before router start,
 * -ETIMEDOUT for no complete reply (including unknown interfaces), or -EBADMSG
 * for an inconsistent reply. Output is unchanged on failure. The query itself
 * contributes traffic; counters are an observation, not an atomic snapshot.
 */
int kfsw_csp_interface_stats_read(uint16_t node, const char *name, uint32_t timeout_ms,
				  struct kfsw_csp_interface_stats *stats);

struct kfsw_csp_clock {
	int32_t seconds;      /**< Unix seconds from zero through INT32_MAX. */
	uint32_t nanoseconds; /**< Fraction of a second, 0 to 999999999. */
};

/**
 * @brief Read this node's RTC clock.
 *
 * A missing or unrepresentable reading returns zero in both fields.
 * The underlying platform clock may have a wider range.
 */
void kfsw_csp_clock_get(struct kfsw_csp_clock *clock);

/**
 * @brief Whether a clock reading has been set.
 */
bool kfsw_csp_clock_is_set(const struct kfsw_csp_clock *clock);

/**
 * @brief Set this node's RTC clock.
 *
 * Returns 0 on success, -EINVAL for a missing or invalid value, -ENOTSUP
 * when the clock is unavailable, or -EIO for other clock failures.
 * Incoming CMP writes outside the public clock range are dropped.
 */
int kfsw_csp_clock_set(const struct kfsw_csp_clock *clock);

/**
 * @brief Read another node's RTC clock.
 *
 * Returns 0 and fills @p clock, or a negative errno: -EINVAL for node 0 or an
 * address from KFSW_CSP_BROADCAST_ADDRESS up. A node whose clock was never set
 * answers zero seconds. Before router start this returns -ENETDOWN.
 * A mismatched reply or an unrepresentable timestamp returns -EBADMSG
 * and leaves @p clock unchanged.
 */
int kfsw_csp_clock_read(uint16_t node, uint32_t timeout_ms, struct kfsw_csp_clock *clock);

/**
 * @brief Set another node's clock.
 *
 * @p clock is filled with the time the node reads back after setting it. The
 * link delay is not compensated. An unset clock or a nanosecond field of one
 * second or more returns -EINVAL. The address, router and reply checks from
 * kfsw_csp_clock_read() also apply.
 */
int kfsw_csp_clock_write(uint16_t node, uint32_t timeout_ms, struct kfsw_csp_clock *clock);

/* Field sizes are defined here so callers don't need the libcsp headers. */
#define KFSW_CSP_IDENTITY_HOSTNAME_SIZE 21U
#define KFSW_CSP_IDENTITY_MODEL_SIZE 31U
#define KFSW_CSP_IDENTITY_REVISION_SIZE 21U
#define KFSW_CSP_IDENTITY_DATE_SIZE 13U
#define KFSW_CSP_IDENTITY_TIME_SIZE 10U

/** Remote CSP identity. Every field is NUL-terminated. */
struct kfsw_csp_identity {
	char hostname[KFSW_CSP_IDENTITY_HOSTNAME_SIZE];
	char model[KFSW_CSP_IDENTITY_MODEL_SIZE];
	char revision[KFSW_CSP_IDENTITY_REVISION_SIZE];
	char date[KFSW_CSP_IDENTITY_DATE_SIZE];
	char time[KFSW_CSP_IDENTITY_TIME_SIZE];
};

/**
 * @brief Ask a remote node to identify itself.
 * Gets the hostname, model, revision, and build date and time.
 *
 * @param node Remote CSP address.
 * @param timeout_ms Reply timeout in milliseconds.
 * @param[out] identity Destination identity.
 *
 * @retval CSP_ERR_NONE The node answered.
 * @retval CSP_ERR_INVAL CSP is not running, @p identity is NULL, or the
 *                       address is out of range, or the reply is inconsistent.
 * @retval CSP_ERR_TIMEDOUT No answer arrived in time.
 */
int kfsw_csp_identify(uint16_t node, uint32_t timeout_ms, struct kfsw_csp_identity *identity);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
