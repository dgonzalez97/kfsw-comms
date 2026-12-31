#include <errno.h>
#include <string.h>

#include <csp/csp.h>

#include <kfsw/comms/csp.h>

int kfsw_csp_listen(csp_socket_t *socket, uint8_t port, uint32_t options)
{
	struct kfsw_csp_info info;
	int result = 0;

	(void)kfsw_csp_get_info(&info);
	if (!info.initialized || !info.router_running) {
		return -EACCES;
	}

	memset(socket, 0, sizeof(*socket));
	socket->opts = options;
	/* Listen first, so the port has a queue as soon as it is bound. */
	if (csp_listen(socket, 1U) != CSP_ERR_NONE) {
		result = -EIO;
	} else if (csp_bind(socket, port) != CSP_ERR_NONE) {
		result = -EADDRINUSE;
	}
	if (result != 0) {
		(void)csp_socket_close(socket);
	}
	return result;
}
