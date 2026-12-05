#include <zephyr/kernel.h>
#include <pthread.h>
#include <zmq.h>
#include <errno.h>
#include <csp/csp.h>
#include <csp/csp_id.h>
#include <csp/interfaces/csp_if_zmqhub.h>

/* The maintained driver expects pthread_create and a blocking receive. A host
 * pthread cannot call Zephyr's CSP queues, and a blocking host receive would
 * stall native_sim. Run its unchanged task in Zephyr and poll nonblocking.
 * libzmq's internal host threads never enter Zephyr. */
static K_THREAD_STACK_DEFINE(rx_stack, 4096);
static struct k_thread rx_thread;
static void *(*rx_task)(void *);
static void *rx_argument;
static bool opened;

int kfsw_zmq_thread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*entry)(void *),
			   void *arg);
int kfsw_zmq_recv(zmq_msg_t *msg, void *socket, int flags);
int kfsw_zmq_open(void);

static void receive_task(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	rx_task(rx_argument);
}

int kfsw_zmq_thread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*entry)(void *),
			   void *arg)
{
	ARG_UNUSED(thread);
	ARG_UNUSED(attr);
	rx_task = entry;
	rx_argument = arg;
	k_thread_create(&rx_thread, rx_stack, K_THREAD_STACK_SIZEOF(rx_stack), receive_task, NULL,
			NULL, NULL, CONFIG_KFSW_CSP_ROUTER_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&rx_thread, "csp_zmq_rx");
	return 0;
}

int kfsw_zmq_recv(zmq_msg_t *msg, void *socket, int flags)
{
	int result;

	do {
		result = zmq_msg_recv(msg, socket, flags | ZMQ_DONTWAIT);
		if (result < 0 && zmq_errno() == EAGAIN) {
			/* PROVISIONAL 1 ms polling period, rounded to kernel ticks. */
			k_sleep(K_MSEC(1));
		} else {
			return result;
		}
	} while (true);
}

int kfsw_zmq_open(void)
{
	char tx[100];
	char rx[100];
	csp_iface_t *iface;
	int result;

	if (opened) {
		return CSP_ERR_NONE;
	}
	result = csp_zmqhub_make_endpoint(CONFIG_KFSW_CSP_ZMQ_HOST,
					  CONFIG_KFSW_CSP_ZMQ_PROXY_SUB_PORT, tx, sizeof(tx));
	if (result != CSP_ERR_NONE) {
		return result;
	}
	result = csp_zmqhub_make_endpoint(CONFIG_KFSW_CSP_ZMQ_HOST,
					  CONFIG_KFSW_CSP_ZMQ_PROXY_PUB_PORT, rx, sizeof(rx));
	if (result != CSP_ERR_NONE) {
		return result;
	}
	result = csp_zmqhub_init_w_name_endpoints_rxfilter("ZMQ", CONFIG_KFSW_CSP_ADDRESS, NULL, 0,
							   tx, rx, 0, &iface);
	if (result == CSP_ERR_NONE) {
		/* Exact local address; off-node traffic follows the route table. */
		iface->netmask = csp_id_get_host_bits();
		opened = true;
	}
	return result;
}
