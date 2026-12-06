#ifndef KFSW_COMMS_UART_LINK_H
#define KFSW_COMMS_UART_LINK_H

/**
 * Private KISS command 0x0E. Not a general KISS command: only updated
 * endpoints understand it. Frames are intercepted before libcsp.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <kfsw/comms/uart.h>

#define KFSW_UART_LINK_CMD 0x0EU
#define KFSW_UART_LINK_BODY_SIZE 60U
#define KFSW_UART_LINK_WIRE_MAX 123U
#define KFSW_UART_LINK_DEADLINE_MS 1000
#define KFSW_UART_LINK_MIN_BAUD 9600U
#define KFSW_UART_LINK_VERSION 1U
#define KFSW_UART_LINK_REQUEST 1U
#define KFSW_UART_LINK_RESPONSE 2U
#define KFSW_UART_LINK_STATUS_AGREE 0U
#define KFSW_UART_LINK_STATUS_MISMATCH 1U
#define KFSW_UART_LINK_FLAG_SOFTWARE 0x01U

#define KFSW_UART_TX_FREE 0
#define KFSW_UART_TX_CSP 1
#define KFSW_UART_TX_LINK 2
#define KFSW_UART_TX_QUARANTINE 3

#define KFSW_KISS_FEND 0xC0U
#define KFSW_KISS_FESC 0xDBU
#define KFSW_KISS_TFEND 0xDCU
#define KFSW_KISS_TFESC 0xDDU
#define KFSW_KISS_TNC_DATA 0x00U

struct kfsw_uart_link_fields {
	uint8_t version;
	uint8_t type;
	uint8_t status;
	uint8_t flags;
	uint64_t token;
	uint32_t initiator_baud;
	uint32_t responder_baud;
	uint8_t pattern[32];
};

enum kfsw_uart_kiss_state {
	KFSW_KISS_HUNT = 0,
	KFSW_KISS_CMD,
	KFSW_KISS_CSP,
	KFSW_KISS_CSP_ESC,
	KFSW_KISS_LINK,
	KFSW_KISS_LINK_ESC,
	KFSW_KISS_DROP,
	KFSW_KISS_DROP_ESC,
};

struct kfsw_uart_kiss_parser {
	uint8_t state;
	uint8_t body[KFSW_UART_LINK_BODY_SIZE];
	uint8_t body_len;
	bool overflow;
	uint32_t malformed;
	uint32_t dropped;
};

enum kfsw_uart_link_phase {
	KFSW_UART_LINK_PHASE_IDLE = 0,
	KFSW_UART_LINK_PHASE_INIT_TX,
	KFSW_UART_LINK_PHASE_INIT_WAIT,
	KFSW_UART_LINK_PHASE_RESP_ARM,
	KFSW_UART_LINK_PHASE_RESP_TX,
	KFSW_UART_LINK_PHASE_DONE,
};

/** Caller serializes every call for one engine. */
struct kfsw_uart_link_engine {
	struct kfsw_uart_kiss_parser parser;
	enum kfsw_uart_link_phase phase;
	bool enabled;
	bool settings_ok;
	bool reserved;
	bool finished;
	bool token_valid;
	bool tx_kick;
	bool saw_hw_error;
	bool saw_malformed;
	bool saw_drop;
	bool hw_errors_available;
	bool hw_known;
	bool quarantine;
	uint8_t local_flags;
	uint64_t token;
	uint64_t token_used;
	int64_t deadline_ms;
	int64_t last_accept_ms;
	uint32_t local_baud;
	uint32_t remote_baud;
	uint32_t raw_rx;
	uint32_t attempts;
	uint32_t passes;
	uint32_t failures;
	uint32_t malformed;
	uint32_t drops;
	uint32_t hw_framing;
	uint32_t hw_parity;
	uint32_t hw_overrun;
	uint32_t base_raw;
	uint32_t base_malformed;
	uint32_t base_drops;
	uint32_t base_framing;
	uint32_t base_parity;
	uint32_t base_overrun;
	uint8_t tx[KFSW_UART_LINK_WIRE_MAX];
	size_t tx_len;
	size_t tx_sent;
	struct kfsw_uart_test_result result;
};

typedef void (*kfsw_uart_link_body_fn)(const uint8_t body[KFSW_UART_LINK_BODY_SIZE], void *user);

uint32_t kfsw_uart_link_crc32c(const uint8_t *data, size_t length);
void kfsw_uart_link_pattern(uint8_t pattern[32], bool complement);
void kfsw_uart_link_seal(uint8_t body[KFSW_UART_LINK_BODY_SIZE]);
bool kfsw_uart_link_parse(const uint8_t body[KFSW_UART_LINK_BODY_SIZE],
			  struct kfsw_uart_link_fields *fields);
void kfsw_uart_link_fill(uint8_t body[KFSW_UART_LINK_BODY_SIZE],
			 const struct kfsw_uart_link_fields *fields);
size_t kfsw_uart_link_encode(const uint8_t body[KFSW_UART_LINK_BODY_SIZE], uint8_t *wire,
			     size_t capacity);

void kfsw_uart_kiss_reset(struct kfsw_uart_kiss_parser *parser);
void kfsw_uart_kiss_feed(struct kfsw_uart_kiss_parser *parser, const uint8_t *data, size_t length,
			 uint8_t *csp, size_t csp_capacity, size_t *csp_length,
			 kfsw_uart_link_body_fn on_body, void *user);

struct kfsw_uart_link_message {
	bool valid;
	struct kfsw_uart_link_fields fields;
	uint8_t response[KFSW_UART_LINK_WIRE_MAX];
	size_t response_len;
};

void kfsw_uart_link_decode(const uint8_t *body, uint32_t baud, uint8_t flags,
			   struct kfsw_uart_link_message *message);
void kfsw_uart_link_engine_message(struct kfsw_uart_link_engine *engine,
				   const struct kfsw_uart_link_message *message, int64_t now_ms);
void kfsw_uart_link_engine_init(struct kfsw_uart_link_engine *engine, uint32_t baud, uint8_t flags,
				bool enabled, bool settings_ok);
int kfsw_uart_link_engine_begin(struct kfsw_uart_link_engine *engine, int64_t now_ms,
				uint64_t token);
size_t kfsw_uart_link_engine_rx(struct kfsw_uart_link_engine *engine, const uint8_t *data,
				size_t length, int64_t now_ms, int hw_error, uint8_t *csp,
				size_t csp_capacity);
void kfsw_uart_link_engine_tx_committed(struct kfsw_uart_link_engine *engine, int64_t now_ms);
void kfsw_uart_link_engine_tx_aborted(struct kfsw_uart_link_engine *engine);
void kfsw_uart_link_engine_tx_progress(struct kfsw_uart_link_engine *engine, size_t accepted,
				       bool complete, int error, int64_t now_ms);
void kfsw_uart_link_engine_tick(struct kfsw_uart_link_engine *engine, int64_t now_ms);

#endif
