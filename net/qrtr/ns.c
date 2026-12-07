// SPDX-License-Identifier: GPL-2.0
/*
 * In-kernel QRTR Name Service for 4.19 (backported concept from Linux 5.4+)
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <net/sock.h>

struct qrtr_server {
	struct list_head list;
	unsigned int service;
	unsigned int instance;
	unsigned int node;
	unsigned int port;
};

struct qrtr_lookup {
	struct list_head list;
	unsigned int service;
	unsigned int instance;
	unsigned int node;
	unsigned int port;
};

static struct {
	struct socket *sock;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct list_head servers;
	struct list_head lookups;
	struct mutex lock;
	unsigned int local_node;
} qrtr_ns = {
	.servers = LIST_HEAD_INIT(qrtr_ns.servers),
	.lookups = LIST_HEAD_INIT(qrtr_ns.lookups),
	.lock = __MUTEX_INITIALIZER(qrtr_ns.lock),
};

static int qrtr_ns_send(unsigned int node, unsigned int port,
			const struct qrtr_ctrl_pkt *pkt)
{
	struct sockaddr_qrtr dst = { AF_QIPCRTR, node, port };
	struct msghdr msg = { .msg_name = &dst, .msg_namelen = sizeof(dst) };
	struct kvec iv = { .iov_base = (void *)pkt, .iov_len = sizeof(*pkt) };

	return kernel_sendmsg(qrtr_ns.sock, &msg, &iv, 1, sizeof(*pkt));
}

static void qrtr_ns_say_hello(struct sockaddr_qrtr *dst)
{
	struct qrtr_ctrl_pkt pkt = {
		.cmd = cpu_to_le32(QRTR_TYPE_HELLO),
	};

	qrtr_ns_send(dst->sq_node, dst->sq_port, &pkt);
}

static void qrtr_ns_announce_server(struct qrtr_server *srv,
				    struct sockaddr_qrtr *dst, int cmd)
{
	struct qrtr_ctrl_pkt pkt = {
		.cmd = cpu_to_le32(cmd),
		.server = {
			.service = cpu_to_le32(srv->service),
			.instance = cpu_to_le32(srv->instance),
			.node = cpu_to_le32(srv->node),
			.port = cpu_to_le32(srv->port),
		},
	};

	qrtr_ns_send(dst->sq_node, dst->sq_port, &pkt);
}

static bool qrtr_ns_match(struct qrtr_server *srv, unsigned int service,
			  unsigned int instance)
{
	if (srv->service != service)
		return false;
	if (!instance)
		return true;
	return srv->instance == instance;
}

static void qrtr_ns_hello(struct sockaddr_qrtr *sq)
{
	struct qrtr_server *srv;

	qrtr_ns_say_hello(sq);

	mutex_lock(&qrtr_ns.lock);
	list_for_each_entry(srv, &qrtr_ns.servers, list) {
		if (srv->node == qrtr_ns.local_node)
			qrtr_ns_announce_server(srv, sq, QRTR_TYPE_NEW_SERVER);
	}
	mutex_unlock(&qrtr_ns.lock);
}

static void qrtr_ns_new_server(unsigned int service, unsigned int instance,
			       unsigned int node, unsigned int port)
{
	struct qrtr_server *srv;
	struct qrtr_lookup *lkp;

	mutex_lock(&qrtr_ns.lock);
	list_for_each_entry(srv, &qrtr_ns.servers, list) {
		if (srv->service == service && srv->instance == instance &&
		    srv->node == node && srv->port == port) {
			mutex_unlock(&qrtr_ns.lock);
			return;
		}
	}

	srv = kzalloc(sizeof(*srv), GFP_KERNEL);
	if (!srv) {
		mutex_unlock(&qrtr_ns.lock);
		return;
	}
	srv->service = service;
	srv->instance = instance;
	srv->node = node;
	srv->port = port;
	list_add_tail(&srv->list, &qrtr_ns.servers);

	list_for_each_entry(lkp, &qrtr_ns.lookups, list) {
		if (qrtr_ns_match(srv, lkp->service, lkp->instance)) {
			struct sockaddr_qrtr dst = { AF_QIPCRTR, lkp->node, lkp->port };
			qrtr_ns_announce_server(srv, &dst, QRTR_TYPE_NEW_SERVER);
		}
	}
	mutex_unlock(&qrtr_ns.lock);

	pr_info("qrtr_ns: new server %u:0x%x @ %u:%u\n",
		service, instance, node, port);
}

static void qrtr_ns_del_server(unsigned int service, unsigned int instance,
			       unsigned int node, unsigned int port)
{
	struct qrtr_server *srv, *tmp;
	struct qrtr_lookup *lkp;

	mutex_lock(&qrtr_ns.lock);
	list_for_each_entry_safe(srv, tmp, &qrtr_ns.servers, list) {
		if (srv->service == service && srv->instance == instance &&
		    srv->node == node && srv->port == port) {
			list_for_each_entry(lkp, &qrtr_ns.lookups, list) {
				if (qrtr_ns_match(srv, lkp->service, lkp->instance)) {
					struct sockaddr_qrtr dst = { AF_QIPCRTR, lkp->node, lkp->port };
					qrtr_ns_announce_server(srv, &dst, QRTR_TYPE_DEL_SERVER);
				}
			}
			list_del(&srv->list);
			kfree(srv);
		}
	}
	mutex_unlock(&qrtr_ns.lock);
}

static void qrtr_ns_bye(unsigned int node)
{
	struct qrtr_server *srv, *tmp;
	struct qrtr_lookup *lkp, *ltmp;

	mutex_lock(&qrtr_ns.lock);
	list_for_each_entry_safe(srv, tmp, &qrtr_ns.servers, list) {
		if (srv->node == node) {
			list_for_each_entry(lkp, &qrtr_ns.lookups, list) {
				if (qrtr_ns_match(srv, lkp->service, lkp->instance)) {
					struct sockaddr_qrtr dst = { AF_QIPCRTR, lkp->node, lkp->port };
					qrtr_ns_announce_server(srv, &dst, QRTR_TYPE_DEL_SERVER);
				}
			}
			list_del(&srv->list);
			kfree(srv);
		}
	}
	list_for_each_entry_safe(lkp, ltmp, &qrtr_ns.lookups, list) {
		if (lkp->node == node) {
			list_del(&lkp->list);
			kfree(lkp);
		}
	}
	mutex_unlock(&qrtr_ns.lock);
}

static void qrtr_ns_del_client(unsigned int node, unsigned int port)
{
	struct qrtr_server *srv, *tmp;
	struct qrtr_lookup *lkp, *ltmp;

	mutex_lock(&qrtr_ns.lock);
	list_for_each_entry_safe(srv, tmp, &qrtr_ns.servers, list) {
		if (srv->node == node && srv->port == port) {
			list_for_each_entry(lkp, &qrtr_ns.lookups, list) {
				if (qrtr_ns_match(srv, lkp->service, lkp->instance)) {
					struct sockaddr_qrtr dst = { AF_QIPCRTR, lkp->node, lkp->port };
					qrtr_ns_announce_server(srv, &dst, QRTR_TYPE_DEL_SERVER);
				}
			}
			list_del(&srv->list);
			kfree(srv);
		}
	}
	list_for_each_entry_safe(lkp, ltmp, &qrtr_ns.lookups, list) {
		if (lkp->node == node && lkp->port == port) {
			list_del(&lkp->list);
			kfree(lkp);
		}
	}
	mutex_unlock(&qrtr_ns.lock);
}

static void qrtr_ns_new_lookup(unsigned int service, unsigned int instance,
			       struct sockaddr_qrtr *sq)
{
	struct qrtr_lookup *lkp;
	struct qrtr_server *srv;
	struct qrtr_ctrl_pkt end_pkt = {
		.cmd = cpu_to_le32(QRTR_TYPE_NEW_SERVER),
	};

	mutex_lock(&qrtr_ns.lock);
	lkp = kzalloc(sizeof(*lkp), GFP_KERNEL);
	if (lkp) {
		lkp->service = service;
		lkp->instance = instance;
		lkp->node = sq->sq_node;
		lkp->port = sq->sq_port;
		list_add_tail(&lkp->list, &qrtr_ns.lookups);
	}

	list_for_each_entry(srv, &qrtr_ns.servers, list) {
		if (qrtr_ns_match(srv, service, instance))
			qrtr_ns_announce_server(srv, sq, QRTR_TYPE_NEW_SERVER);
	}
	mutex_unlock(&qrtr_ns.lock);

	/* Sentinel packet with all-zero fields terminates lookup */
	qrtr_ns_send(sq->sq_node, sq->sq_port, &end_pkt);
}

static void qrtr_ns_del_lookup(unsigned int service, unsigned int instance,
			       struct sockaddr_qrtr *sq)
{
	struct qrtr_lookup *lkp, *tmp;

	mutex_lock(&qrtr_ns.lock);
	list_for_each_entry_safe(lkp, tmp, &qrtr_ns.lookups, list) {
		if (lkp->service == service && lkp->instance == instance &&
		    lkp->node == sq->sq_node && lkp->port == sq->sq_port) {
			list_del(&lkp->list);
			kfree(lkp);
		}
	}
	mutex_unlock(&qrtr_ns.lock);
}

static void qrtr_ns_worker(struct work_struct *work)
{
	struct sockaddr_qrtr sq;
	struct qrtr_ctrl_pkt pkt;
	struct msghdr msg = { .msg_name = &sq, .msg_namelen = sizeof(sq) };
	struct kvec iv = { .iov_base = &pkt, .iov_len = sizeof(pkt) };
	ssize_t msglen;

	for (;;) {
		memset(&sq, 0, sizeof(sq));
		memset(&pkt, 0, sizeof(pkt));
		msglen = kernel_recvmsg(qrtr_ns.sock, &msg, &iv, 1,
					sizeof(pkt), MSG_DONTWAIT);
		if (msglen == -EAGAIN)
			break;
		if (msglen < 4)
			continue;

		switch (le32_to_cpu(pkt.cmd)) {
		case QRTR_TYPE_HELLO:
			qrtr_ns_hello(&sq);
			break;
		case QRTR_TYPE_BYE:
			qrtr_ns_bye(sq.sq_node);
			break;
		case QRTR_TYPE_NEW_SERVER:
			qrtr_ns_new_server(le32_to_cpu(pkt.server.service),
					   le32_to_cpu(pkt.server.instance),
					   le32_to_cpu(pkt.server.node) ?: sq.sq_node,
					   le32_to_cpu(pkt.server.port) ?: sq.sq_port);
			break;
		case QRTR_TYPE_DEL_SERVER:
			qrtr_ns_del_server(le32_to_cpu(pkt.server.service),
					   le32_to_cpu(pkt.server.instance),
					   le32_to_cpu(pkt.server.node) ?: sq.sq_node,
					   le32_to_cpu(pkt.server.port) ?: sq.sq_port);
			break;
		case QRTR_TYPE_DEL_CLIENT:
			qrtr_ns_del_client(le32_to_cpu(pkt.client.node),
					   le32_to_cpu(pkt.client.port));
			break;
		case QRTR_TYPE_NEW_LOOKUP:
			qrtr_ns_new_lookup(le32_to_cpu(pkt.server.service),
					   le32_to_cpu(pkt.server.instance),
					   &sq);
			break;
		case QRTR_TYPE_DEL_LOOKUP:
			qrtr_ns_del_lookup(le32_to_cpu(pkt.server.service),
					   le32_to_cpu(pkt.server.instance),
					   &sq);
			break;
		}
	}
}

static void qrtr_ns_data_ready(struct sock *sk)
{
	queue_work(qrtr_ns.wq, &qrtr_ns.work);
}

static int __init qrtr_ns_init(void)
{
	struct sockaddr_qrtr sq = {
		.sq_family = AF_QIPCRTR,
		.sq_node = 0,
		.sq_port = QRTR_PORT_CTRL,
	};
	int ret;

	qrtr_ns.wq = alloc_workqueue("qrtr_ns_wq", WQ_UNBOUND | WQ_FREEZABLE, 1);
	if (!qrtr_ns.wq)
		return -ENOMEM;

	INIT_WORK(&qrtr_ns.work, qrtr_ns_worker);

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM, 0, &qrtr_ns.sock);
	if (ret < 0) {
		pr_err("qrtr_ns: sock_create_kern failed: %d\n", ret);
		goto err_wq;
	}

	ret = kernel_getsockname(qrtr_ns.sock, (struct sockaddr *)&sq);
	if (ret < 0) {
		pr_err("qrtr_ns: kernel_getsockname failed: %d\n", ret);
		goto err_sock;
	}
	qrtr_ns.local_node = sq.sq_node;
	sq.sq_port = QRTR_PORT_CTRL;

	ret = kernel_bind(qrtr_ns.sock, (struct sockaddr *)&sq, sizeof(sq));
	if (ret < 0) {
		pr_err("qrtr_ns: kernel_bind failed: %d\n", ret);
		goto err_sock;
	}

	qrtr_ns.sock->sk->sk_data_ready = qrtr_ns_data_ready;

	pr_info("qrtr_ns: in-kernel name service started (node=%u)\n",
		qrtr_ns.local_node);
	return 0;

err_sock:
	sock_release(qrtr_ns.sock);
	qrtr_ns.sock = NULL;
err_wq:
	destroy_workqueue(qrtr_ns.wq);
	qrtr_ns.wq = NULL;
	return ret;
}
late_initcall(qrtr_ns_init);
