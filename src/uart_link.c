#include "uart_link.h"

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/uart.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

static const uint8_t pattern_atom[8] = {0x00U, 0xFFU, 0x55U, 0xAAU, 0xC0U, 0xDBU, 0x33U, 0xCCU};

uint32_t kfsw_uart_link_crc32c(const uint8_t *data, size_t length)
{
	uint32_t crc = 0xFFFFFFFFU;

	for (size_t i = 0U; i < length; i++) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; bit++) {
			uint32_t mask = -(crc & 1U);

			crc = (crc >> 1) ^ (0x82F63B78U & mask);
		}
	}

	return crc ^ 0xFFFFFFFFU;
}

static uint32_t frame_crc(const uint8_t body[KFSW_UART_LINK_BODY_SIZE])
{
	uint8_t command = KFSW_UART_LINK_CMD;
	uint32_t crc = 0xFFFFFFFFU;

	crc ^= command;
	for (int bit = 0; bit < 8; bit++) {
		uint32_t mask = -(crc & 1U);

		crc = (crc >> 1) ^ (0x82F63B78U & mask);
	}
	for (size_t i = 0U; i < 56U; i++) {
		crc ^= body[i];
		for (int bit = 0; bit < 8; bit++) {
			uint32_t mask = -(crc & 1U);

			crc = (crc >> 1) ^ (0x82F63B78U & mask);
		}
	}

	return crc ^ 0xFFFFFFFFU;
}

void kfsw_uart_link_pattern(uint8_t pattern[32], bool complement)
{
	for (size_t i = 0U; i < 4U; i++) {
		memcpy(&pattern[i * 8U], pattern_atom, sizeof(pattern_atom));
	}
	if (complement) {
		for (size_t i = 0U; i < 32U; i++) {
			pattern[i] = (uint8_t)~pattern[i];
		}
	}
}

void kfsw_uart_link_seal(uint8_t body[KFSW_UART_LINK_BODY_SIZE])
{
	sys_put_be32(frame_crc(body), &body[56]);
}

void kfsw_uart_link_fill(uint8_t body[KFSW_UART_LINK_BODY_SIZE],
			 const struct kfsw_uart_link_fields *fields)
{
	memset(body, 0, KFSW_UART_LINK_BODY_SIZE);
	body[0] = 'K';
	body[1] = 'U';
	body[2] = 'A';
	body[3] = 'R';
	body[4] = fields->version;
	body[5] = fields->type;
	body[6] = fields->status;
	body[7] = fields->flags;
	sys_put_be64(fields->token, &body[8]);
	sys_put_be32(fields->initiator_baud, &body[16]);
	sys_put_be32(fields->responder_baud, &body[20]);
	memcpy(&body[24], fields->pattern, 32U);
	kfsw_uart_link_seal(body);
}

bool kfsw_uart_link_parse(const uint8_t body[KFSW_UART_LINK_BODY_SIZE],
			  struct kfsw_uart_link_fields *fields)
{
	uint32_t expect;

	if (body == NULL || fields == NULL) {
		return false;
	}
	expect = frame_crc(body);
	if (sys_get_be32(&body[56]) != expect || memcmp(body, "KUAR", 4) != 0 ||
	    body[4] != KFSW_UART_LINK_VERSION) {
		return false;
	}
	fields->version = body[4];
	fields->type = body[5];
	fields->status = body[6];
	fields->flags = body[7];
	fields->token = sys_get_be64(&body[8]);
	fields->initiator_baud = sys_get_be32(&body[16]);
	fields->responder_baud = sys_get_be32(&body[20]);
	memcpy(fields->pattern, &body[24], 32U);
	return true;
}

size_t kfsw_uart_link_encode(const uint8_t body[KFSW_UART_LINK_BODY_SIZE], uint8_t *wire,
			     size_t capacity)
{
	size_t used = 0U;

	if (wire == NULL || capacity < 3U) {
		return 0U;
	}
	wire[used++] = KFSW_KISS_FEND;
	wire[used++] = KFSW_UART_LINK_CMD;
	for (size_t i = 0U; i < KFSW_UART_LINK_BODY_SIZE; i++) {
		uint8_t byte = body[i];

		if (byte == KFSW_KISS_FEND || byte == KFSW_KISS_FESC) {
			if (used + 2U >= capacity) {
				return 0U;
			}
			wire[used++] = KFSW_KISS_FESC;
			byte = byte == KFSW_KISS_FEND ? KFSW_KISS_TFEND : KFSW_KISS_TFESC;
		} else if (used + 1U >= capacity) {
			return 0U;
		}
		wire[used++] = byte;
	}
	if (used >= capacity) {
		return 0U;
	}
	wire[used++] = KFSW_KISS_FEND;
	return used;
}

void kfsw_uart_kiss_reset(struct kfsw_uart_kiss_parser *parser)
{
	memset(parser, 0, sizeof(*parser));
}

static void emit_csp(struct kfsw_uart_kiss_parser *parser, uint8_t *csp, size_t capacity,
		     size_t *used, uint8_t byte)
{
	if (csp != NULL && used != NULL && *used < capacity) {
		csp[(*used)++] = byte;
	} else {
		parser->dropped++;
	}
}

void kfsw_uart_kiss_feed(struct kfsw_uart_kiss_parser *parser, const uint8_t *data, size_t length,
			 uint8_t *csp, size_t csp_capacity, size_t *csp_length,
			 kfsw_uart_link_body_fn on_body, void *user)
{
	size_t copied = csp_length != NULL ? *csp_length : 0U;

	for (size_t i = 0U; i < length; i++) {
		uint8_t byte = data[i];

		switch (parser->state) {
		case KFSW_KISS_HUNT:
			if (byte == KFSW_KISS_FEND) {
				parser->state = KFSW_KISS_CMD;
			}
			break;
		case KFSW_KISS_CMD:
			if (byte == KFSW_KISS_FEND) {
				break;
			}
			if (byte == KFSW_KISS_TNC_DATA) {
				emit_csp(parser, csp, csp_capacity, &copied, KFSW_KISS_FEND);
				emit_csp(parser, csp, csp_capacity, &copied, KFSW_KISS_TNC_DATA);
				parser->state = KFSW_KISS_CSP;
			} else if (byte == KFSW_UART_LINK_CMD) {
				parser->body_len = 0U;
				parser->overflow = false;
				parser->state = KFSW_KISS_LINK;
			} else {
				/* Count when the frame reaches its closing delimiter. */
				parser->state = KFSW_KISS_DROP;
			}
			break;
		case KFSW_KISS_CSP:
			emit_csp(parser, csp, csp_capacity, &copied, byte);
			if (byte == KFSW_KISS_FESC) {
				parser->state = KFSW_KISS_CSP_ESC;
			} else if (byte == KFSW_KISS_FEND) {
				/* This delimiter also opens the next frame. */
				parser->state = KFSW_KISS_CMD;
			}
			break;
		case KFSW_KISS_CSP_ESC:
			emit_csp(parser, csp, csp_capacity, &copied, byte);
			parser->state = KFSW_KISS_CSP;
			break;
		case KFSW_KISS_LINK:
			if (byte == KFSW_KISS_FEND) {
				if (!parser->overflow &&
				    parser->body_len == KFSW_UART_LINK_BODY_SIZE &&
				    on_body != NULL) {
					on_body(parser->body, user);
				} else {
					parser->malformed++;
				}
				parser->body_len = 0U;
				parser->overflow = false;
				parser->state = KFSW_KISS_CMD;
			} else if (byte == KFSW_KISS_FESC) {
				parser->state = KFSW_KISS_LINK_ESC;
			} else if (parser->body_len >= KFSW_UART_LINK_BODY_SIZE) {
				parser->overflow = true;
			} else {
				parser->body[parser->body_len++] = byte;
			}
			break;
		case KFSW_KISS_LINK_ESC:
			if (byte == KFSW_KISS_TFEND) {
				byte = KFSW_KISS_FEND;
			} else if (byte == KFSW_KISS_TFESC) {
				byte = KFSW_KISS_FESC;
			} else {
				parser->overflow = false;
				parser->body_len = 0U;
				parser->malformed++;
				parser->state =
					byte == KFSW_KISS_FEND ? KFSW_KISS_CMD : KFSW_KISS_DROP;
				break;
			}
			if (parser->body_len >= KFSW_UART_LINK_BODY_SIZE) {
				parser->overflow = true;
			} else {
				parser->body[parser->body_len++] = byte;
			}
			parser->state = KFSW_KISS_LINK;
			break;
		case KFSW_KISS_DROP:
			if (byte == KFSW_KISS_FESC) {
				parser->state = KFSW_KISS_DROP_ESC;
			} else if (byte == KFSW_KISS_FEND) {
				parser->malformed++;
				parser->state = KFSW_KISS_CMD;
			}
			break;
		case KFSW_KISS_DROP_ESC:
			parser->state = KFSW_KISS_DROP;
			break;
		default:
			parser->state = KFSW_KISS_HUNT;
			break;
		}
	}
	if (csp_length != NULL) {
		*csp_length = copied;
	}
}

static bool pattern_is(const uint8_t pattern[32], bool complement)
{
	uint8_t expect[32];

	kfsw_uart_link_pattern(expect, complement);
	return memcmp(pattern, expect, 32U) == 0;
}

static void capture(struct kfsw_uart_link_engine *engine)
{
	struct kfsw_uart_test_result *result = &engine->result;

	result->token = engine->token_used;
	result->local_baud = engine->local_baud;
	result->remote_baud = engine->remote_baud;
	result->tx_bytes = engine->tx_sent;
	result->rx_bytes = engine->raw_rx - engine->base_raw;
	result->delta_raw_rx = result->rx_bytes;
	result->delta_malformed = engine->malformed - engine->base_malformed;
	result->delta_drops = engine->drops - engine->base_drops;
	result->hw_errors_available = engine->hw_errors_available;
	result->delta_framing = engine->hw_framing - engine->base_framing;
	result->delta_parity = engine->hw_parity - engine->base_parity;
	result->delta_overrun = engine->hw_overrun - engine->base_overrun;
}

static void finish(struct kfsw_uart_link_engine *engine, int error,
		   enum kfsw_uart_test_verdict verdict, enum kfsw_uart_test_cause cause,
		   const char *reason)
{
	if (engine->finished) {
		return;
	}
	engine->finished = true;
	engine->token_valid = false;
	engine->reserved = false;
	engine->tx_kick = false;
	/* Idle, not a terminal phase: the peer may test this UART next. */
	engine->phase = KFSW_UART_LINK_PHASE_IDLE;
	engine->result.error = error;
	engine->result.verdict = verdict;
	engine->result.cause = cause;
	engine->result.reason = reason;
	capture(engine);
	if (verdict == KFSW_UART_TEST_PASS) {
		engine->passes++;
	} else {
		engine->failures++;
	}
	if (engine->tx_sent < engine->tx_len) {
		engine->quarantine = true;
	}
}

static void fail_now(struct kfsw_uart_link_engine *engine, int error, const char *reason)
{
	memset(&engine->result, 0, sizeof(engine->result));
	engine->result.error = error;
	engine->result.verdict = KFSW_UART_TEST_NONE;
	engine->result.cause = KFSW_UART_TEST_CAUSE_DEFINITIVE;
	engine->result.reason = reason;
	engine->result.local_baud = engine->local_baud;
	engine->tx_kick = false;
}

static void note_hw(struct kfsw_uart_link_engine *engine, int hw_error)
{
	if (hw_error < 0) {
		if (!engine->hw_known) {
			engine->hw_errors_available = false;
			engine->hw_known = true;
		}
		return;
	}
	engine->hw_known = true;
	engine->hw_errors_available = true;
	if ((hw_error & UART_ERROR_OVERRUN) != 0) {
		engine->hw_overrun++;
		engine->saw_hw_error = true;
	}
	if ((hw_error & UART_ERROR_PARITY) != 0) {
		engine->hw_parity++;
		engine->saw_hw_error = true;
	}
	if ((hw_error & (UART_ERROR_FRAMING | UART_BREAK)) != 0) {
		engine->hw_framing++;
		engine->saw_hw_error = true;
	}
}

static bool initiator_open(const struct kfsw_uart_link_engine *engine)
{
	return engine->phase == KFSW_UART_LINK_PHASE_INIT_TX ||
	       engine->phase == KFSW_UART_LINK_PHASE_INIT_WAIT;
}

void kfsw_uart_link_decode(const uint8_t *body, uint32_t baud, uint8_t flags,
			   struct kfsw_uart_link_message *message)
{
	struct kfsw_uart_link_fields fields = {0};
	uint8_t response[KFSW_UART_LINK_BODY_SIZE];

	memset(message, 0, sizeof(*message));
	message->valid = kfsw_uart_link_parse(body, &message->fields);
	message->response_len = 0U;
	if (!message->valid || message->fields.type != KFSW_UART_LINK_REQUEST) {
		return;
	}
	fields.version = KFSW_UART_LINK_VERSION;
	fields.type = KFSW_UART_LINK_RESPONSE;
	fields.flags = flags;
	fields.token = message->fields.token;
	fields.initiator_baud = message->fields.initiator_baud;
	fields.responder_baud = baud;
	fields.status = fields.initiator_baud == baud ? KFSW_UART_LINK_STATUS_AGREE
						      : KFSW_UART_LINK_STATUS_MISMATCH;
	kfsw_uart_link_pattern(fields.pattern, true);
	kfsw_uart_link_fill(response, &fields);
	message->response_len =
		kfsw_uart_link_encode(response, message->response, sizeof(message->response));
}

void kfsw_uart_link_engine_message(struct kfsw_uart_link_engine *engine,
				   const struct kfsw_uart_link_message *message, int64_t now_ms)
{
	struct kfsw_uart_link_fields fields = message->fields;

	if (!message->valid) {
		engine->malformed++;
		engine->saw_malformed = true;
		return;
	}
	if (!engine->enabled) {
		engine->malformed++;
		return;
	}
	if (fields.type == KFSW_UART_LINK_REQUEST) {
		if (initiator_open(engine) && engine->token_valid &&
		    fields.token == engine->token && pattern_is(fields.pattern, false)) {
			finish(engine, -EBADMSG, KFSW_UART_TEST_SELF_ECHO,
			       KFSW_UART_TEST_CAUSE_DEFINITIVE, "request returned unchanged");
			return;
		}
		/* A finished local test still has its result. Clear that gate
		 * before accepting, or the receive path would drop the peer's
		 * request and release a responder transmission it did not own.
		 */
		if (engine->finished && engine->phase == KFSW_UART_LINK_PHASE_IDLE) {
			engine->finished = false;
			engine->reserved = false;
			engine->token_valid = false;
		}
		if (fields.responder_baud != 0U || fields.status != KFSW_UART_LINK_STATUS_AGREE ||
		    !pattern_is(fields.pattern, false)) {
			engine->malformed++;
			engine->saw_malformed = true;
			return;
		}
		if (engine->phase != KFSW_UART_LINK_PHASE_IDLE) {
			/* A valid peer request is contention, not corrupt RX evidence. */
			engine->drops++;
			return;
		}
		if (engine->last_accept_ms >= 0 &&
		    now_ms - engine->last_accept_ms < KFSW_UART_LINK_DEADLINE_MS) {
			engine->drops++;
			return;
		}
		engine->last_accept_ms = now_ms;
		engine->deadline_ms = now_ms + KFSW_UART_LINK_DEADLINE_MS;
		engine->phase = KFSW_UART_LINK_PHASE_RESP_ARM;
		engine->token_used = fields.token;
		memcpy(engine->tx, message->response, message->response_len);
		engine->tx_len = message->response_len;
		engine->tx_sent = 0U;
		engine->tx_kick = engine->tx_len > 0U;
		return;
	}
	if (fields.type == KFSW_UART_LINK_RESPONSE) {
		if (!initiator_open(engine) || !engine->token_valid ||
		    fields.token != engine->token) {
			engine->drops++;
			return;
		}
		if (pattern_is(fields.pattern, false)) {
			finish(engine, -EBADMSG, KFSW_UART_TEST_SELF_ECHO,
			       KFSW_UART_TEST_CAUSE_DEFINITIVE,
			       "response kept the request pattern");
			return;
		}
		if (!pattern_is(fields.pattern, true) ||
		    (fields.status != KFSW_UART_LINK_STATUS_AGREE &&
		     fields.status != KFSW_UART_LINK_STATUS_MISMATCH)) {
			engine->malformed++;
			engine->saw_malformed = true;
			return;
		}
		engine->remote_baud = fields.responder_baud;
		if (fields.responder_baud != engine->local_baud ||
		    fields.initiator_baud != engine->local_baud ||
		    fields.status == KFSW_UART_LINK_STATUS_MISMATCH) {
			finish(engine, -ERANGE, KFSW_UART_TEST_BAUD_MISMATCH,
			       KFSW_UART_TEST_CAUSE_DEFINITIVE, "nominal baud disagrees");
			return;
		}
		if (engine->saw_hw_error || engine->saw_malformed || engine->saw_drop) {
			return;
		}
		finish(engine, 0, KFSW_UART_TEST_PASS, KFSW_UART_TEST_CAUSE_DEFINITIVE,
		       "both directions transferred");
		return;
	}
	engine->malformed++;
	engine->saw_malformed = true;
}

void kfsw_uart_link_engine_init(struct kfsw_uart_link_engine *engine, uint32_t baud, uint8_t flags,
				bool enabled, bool settings_ok)
{
	memset(engine, 0, sizeof(*engine));
	engine->local_baud = baud;
	engine->local_flags = flags;
	engine->enabled = enabled;
	engine->settings_ok = settings_ok;
	engine->last_accept_ms = -1;
	engine->result.reason = "";
	engine->result.configuration_source = "devicetree";
}

int kfsw_uart_link_engine_begin(struct kfsw_uart_link_engine *engine, int64_t now_ms,
				uint64_t token)
{
	struct kfsw_uart_link_fields fields = {0};
	uint8_t body[KFSW_UART_LINK_BODY_SIZE];

	if (engine->phase == KFSW_UART_LINK_PHASE_DONE) {
		engine->phase = KFSW_UART_LINK_PHASE_IDLE;
		engine->finished = false;
	}
	if (!engine->enabled) {
		fail_now(engine, -ENOTSUP, "link test disabled");
		return -ENOTSUP;
	}
	if (!engine->settings_ok || engine->local_baud < KFSW_UART_LINK_MIN_BAUD) {
		fail_now(engine, -ENOTSUP, "unsupported UART settings");
		return -ENOTSUP;
	}
	if (engine->phase != KFSW_UART_LINK_PHASE_IDLE || engine->reserved) {
		fail_now(engine, -EBUSY, "transmitter busy");
		return -EBUSY;
	}
	fields.version = KFSW_UART_LINK_VERSION;
	fields.type = KFSW_UART_LINK_REQUEST;
	fields.status = KFSW_UART_LINK_STATUS_AGREE;
	fields.flags = engine->local_flags;
	fields.token = token;
	fields.initiator_baud = engine->local_baud;
	fields.responder_baud = 0U;
	kfsw_uart_link_pattern(fields.pattern, false);
	kfsw_uart_link_fill(body, &fields);
	engine->tx_len = kfsw_uart_link_encode(body, engine->tx, sizeof(engine->tx));
	if (engine->tx_len == 0U) {
		fail_now(engine, -EIO, "request encode failed");
		return -EIO;
	}
	engine->attempts++;
	engine->base_raw = engine->raw_rx;
	engine->base_malformed = engine->malformed;
	engine->base_drops = engine->drops;
	engine->base_framing = engine->hw_framing;
	engine->base_parity = engine->hw_parity;
	engine->base_overrun = engine->hw_overrun;
	engine->saw_hw_error = false;
	engine->saw_malformed = false;
	engine->saw_drop = false;
	engine->token = token;
	engine->token_used = token;
	engine->token_valid = true;
	engine->remote_baud = 0U;
	engine->tx_sent = 0U;
	engine->tx_kick = true;
	engine->reserved = true;
	engine->finished = false;
	engine->quarantine = false;
	engine->deadline_ms = now_ms + KFSW_UART_LINK_DEADLINE_MS;
	engine->phase = KFSW_UART_LINK_PHASE_INIT_TX;
	memset(&engine->result, 0, sizeof(engine->result));
	engine->result.configuration_source = "devicetree";
	engine->result.local_baud = engine->local_baud;
	engine->result.token = token;
	engine->result.reason = "waiting";
	return 0;
}

struct rx_message_context {
	struct kfsw_uart_link_engine *engine;
	int64_t now_ms;
};

static void on_body(const uint8_t *body, void *user)
{
	struct rx_message_context *context = user;
	struct kfsw_uart_link_message message;

	kfsw_uart_link_decode(body, context->engine->local_baud, context->engine->local_flags,
			      &message);
	kfsw_uart_link_engine_message(context->engine, &message, context->now_ms);
}

size_t kfsw_uart_link_engine_rx(struct kfsw_uart_link_engine *engine, const uint8_t *data,
				size_t length, int64_t now_ms, int hw_error, uint8_t *csp,
				size_t csp_capacity)
{
	size_t csp_length = 0U;
	struct rx_message_context context = {engine, now_ms};

	engine->raw_rx += (uint32_t)length;
	note_hw(engine, hw_error);
	kfsw_uart_kiss_feed(&engine->parser, data, length, csp, csp_capacity, &csp_length, on_body,
			    &context);
	if (engine->parser.malformed > 0U) {
		engine->saw_malformed = true;
	}
	engine->malformed += engine->parser.malformed;
	engine->parser.malformed = 0U;
	engine->drops += engine->parser.dropped;
	engine->saw_drop |= engine->parser.dropped > 0U;
	engine->parser.dropped = 0U;
	return csp_length;
}

void kfsw_uart_link_engine_tx_committed(struct kfsw_uart_link_engine *engine, int64_t now_ms)
{
	if (engine->phase != KFSW_UART_LINK_PHASE_RESP_ARM) {
		return;
	}
	engine->phase = KFSW_UART_LINK_PHASE_RESP_TX;
	engine->reserved = true;
	engine->tx_kick = false;
	ARG_UNUSED(now_ms);
}

void kfsw_uart_link_engine_tx_aborted(struct kfsw_uart_link_engine *engine)
{
	if (engine->phase != KFSW_UART_LINK_PHASE_RESP_ARM) {
		return;
	}
	engine->phase = KFSW_UART_LINK_PHASE_IDLE;
	engine->tx_kick = false;
	engine->tx_len = 0U;
	engine->drops++;
}

void kfsw_uart_link_engine_tx_progress(struct kfsw_uart_link_engine *engine, size_t accepted,
				       bool complete, int error, int64_t now_ms)
{
	if (accepted > engine->tx_sent) {
		engine->tx_sent = accepted;
	}
	if (engine->phase == KFSW_UART_LINK_PHASE_RESP_TX) {
		if (error != 0 || now_ms >= engine->deadline_ms) {
			engine->phase = KFSW_UART_LINK_PHASE_IDLE;
			engine->reserved = false;
			engine->quarantine = engine->tx_sent < engine->tx_len || !complete;
			return;
		}
		if (complete && engine->tx_sent >= engine->tx_len) {
			engine->phase = KFSW_UART_LINK_PHASE_IDLE;
			engine->reserved = false;
			engine->quarantine = false;
		}
		return;
	}
	if (!initiator_open(engine)) {
		return;
	}
	if (error != 0 && error != -ETIMEDOUT) {
		engine->quarantine = true;
		finish(engine, -EIO, KFSW_UART_TEST_NONE, KFSW_UART_TEST_CAUSE_DEFINITIVE,
		       "transmitter failure");
		return;
	}
	if (complete && engine->tx_sent >= engine->tx_len &&
	    engine->phase == KFSW_UART_LINK_PHASE_INIT_TX) {
		engine->phase = KFSW_UART_LINK_PHASE_INIT_WAIT;
		return;
	}
	if (now_ms >= engine->deadline_ms && engine->tx_sent < engine->tx_len) {
		engine->quarantine = true;
		finish(engine, -EIO, KFSW_UART_TEST_NONE, KFSW_UART_TEST_CAUSE_DEFINITIVE,
		       "transmitter did not finish");
	}
}

void kfsw_uart_link_engine_tick(struct kfsw_uart_link_engine *engine, int64_t now_ms)
{
	if (engine->phase == KFSW_UART_LINK_PHASE_RESP_TX ||
	    engine->phase == KFSW_UART_LINK_PHASE_RESP_ARM) {
		if (now_ms >= engine->deadline_ms) {
			/* RESP_TX means completion has not been observed, even if the
			 * FIFO accepted every byte. Keep ownership until it drains.
			 */
			engine->quarantine = engine->phase == KFSW_UART_LINK_PHASE_RESP_TX;
			engine->phase = KFSW_UART_LINK_PHASE_IDLE;
			engine->reserved = false;
			engine->tx_kick = false;
		}
		return;
	}
	if (!initiator_open(engine) || now_ms < engine->deadline_ms) {
		return;
	}
	engine->token_valid = false;
	if (engine->tx_sent < engine->tx_len) {
		engine->quarantine = true;
		finish(engine, -EIO, KFSW_UART_TEST_NONE, KFSW_UART_TEST_CAUSE_DEFINITIVE,
		       "transmitter did not finish");
		return;
	}
	if (engine->saw_hw_error || engine->saw_malformed || engine->saw_drop) {
		const char *reason = engine->saw_hw_error ? "UART framing, parity or overrun"
							  : "unclean receive path";

		finish(engine, -EBADMSG, KFSW_UART_TEST_RX_CORRUPT, KFSW_UART_TEST_CAUSE_SUSPECTED,
		       reason);
		return;
	}
	finish(engine, -ETIMEDOUT, KFSW_UART_TEST_NO_RESPONSE, KFSW_UART_TEST_CAUSE_UNDETERMINED,
	       "no returning evidence");
}
