#include <errno.h>
#include <zephyr/drivers/uart.h>
#include <kfsw/platform/time.h>
#include <csp/csp.h>
#include <csp/csp_crc32.h>
#include <csp/csp_id.h>

#include "uart_irq.h"
#include "uart_link.h"

/* PROVISIONAL: bound PL011 software callbacks to one FIFO service per callback. */
#define TX_RETRY_MS 1

#define KISS_FEND 0xc0U
#define KISS_FESC 0xdbU
#define KISS_TFEND 0xdcU
#define KISS_TFESC 0xddU

static void fail_tx(struct kfsw_uart_irq *transport, int error)
{
	transport->faulted = true;
	atomic_add(&transport->failed, transport->count);
	atomic_set(&transport->last_error, error);
	transport->count = 0U;
	uart_irq_tx_disable(transport->device);
	k_timer_stop(&transport->deadline_timer);
}

static void tx_expired(struct k_timer *timer)
{
	struct kfsw_uart_irq *transport = CONTAINER_OF(timer, struct kfsw_uart_irq, deadline_timer);
	k_spinlock_key_t key = k_spin_lock(&transport->lock);
	bool service_tx = false;

	if (transport->count > 0U) {
		int64_t remaining = transport->frames[transport->head].deadline -
				    (int64_t)kfsw_time_monotonic_ms();

		if (remaining <= 0) {
			/* Zephyr has no portable interrupt-UART abort or FIFO purge. */
			fail_tx(transport, -ETIMEDOUT);
		} else if (transport->retry_tx) {
			service_tx = true;
		} else {
			k_timer_start(timer, K_MSEC(remaining), K_NO_WAIT);
		}
	}
	k_spin_unlock(&transport->lock, key);
	if (service_tx) {
		/* PL011 calls back synchronously, with its own callback lock held. */
		uart_irq_tx_enable(transport->device);
	}
}

static void receive_work(struct k_work *work)
{
	struct kfsw_uart_irq *transport = CONTAINER_OF(work, struct kfsw_uart_irq, rx_work);
	size_t length = 0U;
	int result = 0;

	while (length < sizeof(transport->rx_data)) {
		result = uart_poll_in(transport->device, &transport->rx_data[length]);
		if (result < 0) {
			break;
		}
		length++;
	}
	atomic_inc(&transport->rx_batches);
	{
		int hw = (int)atomic_clear(&transport->link_hw);

		if (hw == 0 && atomic_get(&transport->hw_unavailable)) {
			hw = -ENOSYS;
		}

		if (transport->on_rx != NULL) {
			transport->on_rx(transport->link_user, transport->rx_data, length, hw);
		} else if (length > 0U) {
			csp_kiss_rx(transport->iface, transport->rx_data, length, NULL);
		}
	}
	if (length == sizeof(transport->rx_data)) {
		k_work_submit(work);
	} else if (result == -1) {
		uart_irq_rx_enable(transport->device);
	} else {
		/* Unsupported polling cannot safely drain an edge-triggered FIFO. */
		atomic_inc(&transport->rx_errors);
		atomic_set(&transport->rx_last_error, result);
	}
}

static void transmit_irq(struct kfsw_uart_irq *transport)
{
	if (transport->tx_owner != NULL) {
		atomic_val_t owner = atomic_get(transport->tx_owner);

		if (owner == KFSW_UART_TX_LINK) {
			if (transport->link_tx_isr != NULL) {
				transport->link_tx_isr(transport->link_user);
			}
			return;
		}
		if (owner == KFSW_UART_TX_QUARANTINE) {
			uart_irq_tx_disable(transport->device);
			return;
		}
	}

	k_spinlock_key_t key = k_spin_lock(&transport->lock);
	struct kfsw_uart_frame *frame = &transport->frames[transport->head];

	/* A thread-context callback is the PL011 software kick, not a hardware IRQ. */
	if (!k_is_in_isr()) {
		transport->retry_tx = true;
	}

	if (transport->count == 0U || transport->faulted) {
		uart_irq_tx_disable(transport->device);
	} else if ((int64_t)kfsw_time_monotonic_ms() >= frame->deadline) {
		fail_tx(transport, -ETIMEDOUT);
	} else if (transport->offset < frame->length) {
		int ready = uart_irq_tx_ready(transport->device);

		if (ready > 0) {
			int sent =
				uart_fifo_fill(transport->device, &frame->data[transport->offset],
					       (int)(frame->length - transport->offset));

			if (sent <= 0 || (size_t)sent > frame->length - transport->offset) {
				fail_tx(transport, sent < 0 ? sent : -EIO);
			} else {
				transport->offset += (size_t)sent;
			}
		} else if (ready < 0) {
			fail_tx(transport, ready);
		}
	} else {
		int complete = uart_irq_tx_complete(transport->device);

		if (complete == 1) {
			atomic_inc(&transport->completed);
			transport->head = (transport->head + 1U) % ARRAY_SIZE(transport->frames);
			transport->count--;
			transport->offset = 0U;
			if (transport->count == 0U) {
				if (transport->tx_owner != NULL) {
					(void)atomic_cas(transport->tx_owner, KFSW_UART_TX_CSP,
							 KFSW_UART_TX_FREE);
				}
				k_timer_stop(&transport->deadline_timer);
				uart_irq_tx_disable(transport->device);
			} else {
				int64_t remaining = transport->frames[transport->head].deadline -
						    (int64_t)kfsw_time_monotonic_ms();

				if (remaining <= 0) {
					fail_tx(transport, -ETIMEDOUT);
				} else {
					k_timer_start(&transport->deadline_timer, K_MSEC(remaining),
						      K_NO_WAIT);
				}
			}
		} else if (complete < 0) {
			fail_tx(transport, complete);
		}
	}
	if (transport->retry_tx) {
		/* End PL011's callback loop before waiting for FIFO space or wire idle. */
		uart_irq_tx_disable(transport->device);
		if (transport->count > 0U) {
			k_ticks_t now = k_uptime_ticks();
			k_ticks_t next = now + k_ms_to_ticks_ceil32(TX_RETRY_MS);
			k_ticks_t expires = k_timer_expires_ticks(&transport->deadline_timer);

			/* RX notifications must not postpone an already pending TX retry. */
			if (expires <= now || expires > next) {
				k_timer_start(&transport->deadline_timer, K_TIMEOUT_ABS_TICKS(next),
					      K_NO_WAIT);
			}
		}
	}
	k_spin_unlock(&transport->lock, key);
}

static void uart_interrupt(const struct device *device, void *user_data)
{
	struct kfsw_uart_irq *transport = user_data;
	uint32_t started = k_cycle_get_32();

	if (uart_irq_update(device) <= 0) {
		return;
	}
	int hw = uart_err_check(device);

	atomic_set(&transport->hw_unavailable, hw < 0);
	if (hw > 0) {
		atomic_or(&transport->link_hw, hw);
	}
	if (hw > 0) {
		atomic_inc(&transport->rx_errors);
	}
	/* Do not sample rx_ready: it requires an uncapped ISR FIFO drain in Zephyr.
	 * Polling in the worker is portable and leaves the ISR independent of RX load.
	 */
	uart_irq_rx_disable(device);
	if (atomic_get(&transport->rx_last_error) == 0) {
		k_work_submit(&transport->rx_work);
	}
	uint32_t elapsed_us = k_cyc_to_us_floor32(k_cycle_get_32() - started);

	if (elapsed_us > (uint32_t)atomic_get(&transport->rx_irq_max_us)) {
		atomic_set(&transport->rx_irq_max_us, elapsed_us);
	}
	if (elapsed_us > CONFIG_KFSW_CSP_UART_RX_ISR_BUDGET_US) {
		atomic_inc(&transport->rx_irq_over_budget);
	}
	transmit_irq(transport);
}

static int encode_frame(struct kfsw_uart_frame *frame, csp_packet_t *packet)
{
	if (packet->length > CSP_BUFFER_SIZE) {
		return CSP_ERR_INVAL;
	}
#if CSP_ENABLE_KISS_CRC
	if (csp_crc32_append(packet) != CSP_ERR_NONE) {
		return CSP_ERR_TX;
	}
#endif
	csp_id_prepend(packet);
	frame->length = 0U;
	frame->data[frame->length++] = KISS_FEND;
	frame->data[frame->length++] = 0U;
	for (size_t i = 0U; i < packet->frame_length; i++) {
		uint8_t byte = packet->frame_begin[i];

		if (byte == KISS_FEND || byte == KISS_FESC) {
			frame->data[frame->length++] = KISS_FESC;
			byte = byte == KISS_FEND ? KISS_TFEND : KISS_TFESC;
		}
		frame->data[frame->length++] = byte;
	}
	frame->data[frame->length++] = KISS_FEND;
	return CSP_ERR_NONE;
}

int kfsw_uart_irq_send(csp_iface_t *iface, uint16_t via, csp_packet_t *packet, int from_me)
{
	struct kfsw_uart_irq *transport = iface->driver_data;
	k_spinlock_key_t key;
	int result = CSP_ERR_TX;
	bool start_tx = false;

	ARG_UNUSED(via);
	ARG_UNUSED(from_me);
	if (k_is_in_isr() || k_mutex_lock(&transport->encoder_lock,
					  K_MSEC(CONFIG_KFSW_CSP_UART_TX_CALLER_WAIT_MS)) != 0) {
		atomic_inc(&transport->rejected);
		return CSP_ERR_TX;
	}
	if (transport->tx_owner != NULL &&
	    atomic_get(transport->tx_owner) == KFSW_UART_TX_QUARANTINE &&
	    uart_irq_tx_complete(transport->device) == 1) {
		(void)atomic_cas(transport->tx_owner, KFSW_UART_TX_QUARANTINE, KFSW_UART_TX_FREE);
	}
	key = k_spin_lock(&transport->lock);
	bool available = !transport->faulted && transport->count < ARRAY_SIZE(transport->frames);
	k_spin_unlock(&transport->lock, key);
	if (available) {
		result = encode_frame(&transport->staging, packet);
		if (result == CSP_ERR_NONE) {
			key = k_spin_lock(&transport->lock);
			bool took_owner = false;
			bool owner_ok = true;

			if (transport->tx_owner != NULL && transport->count == 0U) {
				took_owner = atomic_cas(transport->tx_owner, KFSW_UART_TX_FREE,
							KFSW_UART_TX_CSP);
				owner_ok = took_owner;
			} else if (transport->tx_owner != NULL &&
				   atomic_get(transport->tx_owner) != KFSW_UART_TX_CSP) {
				owner_ok = false;
			}
			if (transport->faulted || !owner_ok ||
			    transport->count >= ARRAY_SIZE(transport->frames)) {
				if (took_owner) {
					(void)atomic_cas(transport->tx_owner, KFSW_UART_TX_CSP,
							 KFSW_UART_TX_FREE);
				}
				result = CSP_ERR_TX;
			} else {
				size_t tail = (transport->head + transport->count) %
					      ARRAY_SIZE(transport->frames);

				transport->staging.deadline = (int64_t)kfsw_time_monotonic_ms() +
							      CONFIG_KFSW_CSP_UART_TX_DEADLINE_MS;
				transport->frames[tail] = transport->staging;
				if (transport->count++ == 0U) {
					start_tx = true;
					k_timer_start(&transport->deadline_timer,
						      K_MSEC(CONFIG_KFSW_CSP_UART_TX_DEADLINE_MS),
						      K_NO_WAIT);
				}
				atomic_inc(&transport->admitted);
			}
			k_spin_unlock(&transport->lock, key);
		}
	}
	if (start_tx) {
		uart_irq_tx_enable(transport->device);
	}
	if (result == CSP_ERR_NONE) {
		csp_buffer_free(packet);
	} else {
		atomic_inc(&transport->rejected);
	}
	k_mutex_unlock(&transport->encoder_lock);
	return result;
}

int kfsw_uart_irq_open(struct kfsw_uart_irq *transport, const struct device *device,
		       csp_iface_t *iface)
{
	transport->device = device;
	transport->iface = iface;
	k_mutex_init(&transport->encoder_lock);
	k_work_init(&transport->rx_work, receive_work);
	k_timer_init(&transport->deadline_timer, tx_expired, NULL);
	iface->driver_data = transport;
	iface->nexthop = kfsw_uart_irq_send;
	return uart_irq_callback_user_data_set(device, uart_interrupt, transport);
}
