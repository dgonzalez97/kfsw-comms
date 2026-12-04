#ifndef KFSW_COMMS_UART_IRQ_H
#define KFSW_COMMS_UART_IRQ_H

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <csp/interfaces/csp_if_kiss.h>

#define KFSW_UART_FRAME_CAPACITY (2U * (CSP_BUFFER_SIZE + 6U) + 3U)

struct kfsw_uart_frame {
	uint8_t data[KFSW_UART_FRAME_CAPACITY];
	size_t length;
	int64_t deadline;
};

struct kfsw_uart_irq {
	const struct device *device;
	csp_iface_t *iface;
	struct k_spinlock lock;
	struct k_mutex encoder_lock;
	struct k_timer deadline_timer;
	struct k_work rx_work;
	struct kfsw_uart_frame staging;
	struct kfsw_uart_frame frames[CONFIG_KFSW_CSP_UART_TX_QUEUE_DEPTH];
	uint8_t rx_data[CONFIG_KFSW_CSP_UART_RX_BATCH_SIZE];
	size_t head;
	size_t count;
	size_t offset;
	bool faulted;
	bool retry_tx;
	atomic_t admitted;
	atomic_t completed;
	atomic_t rejected;
	atomic_t failed;
	atomic_t rx_errors;
	atomic_t rx_batches;
	atomic_t rx_last_error;
	atomic_t rx_irq_max_us;
	atomic_t rx_irq_over_budget;
	atomic_t last_error;
};

int kfsw_uart_irq_open(struct kfsw_uart_irq *transport, const struct device *device,
		       csp_iface_t *iface);
int kfsw_uart_irq_send(csp_iface_t *iface, uint16_t via, csp_packet_t *packet, int from_me);

#endif
