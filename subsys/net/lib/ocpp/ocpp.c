/*
 * Copyright (c) 2025 Linumiz GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* for strdup() */
#include "ocpp_i.h"

#include <time.h>

#include <zephyr/sys/base64.h>
#include <zephyr/sys/clock.h>

LOG_MODULE_REGISTER(ocpp, CONFIG_OCPP_LOG_LEVEL);

#define OCPP_UPSTREAM_PRIORITY		7
#define OCPP_WS_TIMEOUT			5000
#define OCPP_INTERNAL_MSG_SIZE		(sizeof(struct internal_msg))
#define FILL_PDU_TABLE(_pdu, _spdu)[_pdu] = {_pdu, _spdu, }

struct ocpp_msg_table {
	enum ocpp_pdu_msg pdu;
	char *spdu;
};

static K_KERNEL_STACK_DEFINE(ocpp_int_handler_stack, CONFIG_OCPP_INT_THREAD_STACKSIZE);
static K_KERNEL_STACK_DEFINE(ocpp_wsreader_stack, CONFIG_OCPP_WSREADER_THREAD_STACKSIZE);

K_MSGQ_DEFINE_STATIC(ocpp_iq, OCPP_INTERNAL_MSG_SIZE, CONFIG_OCPP_INTERNAL_MSGQ_CNT,
		     sizeof(uint32_t));

/* ocpp_init() and the internal session allocate these from the kernel heap */
BUILD_ASSERT(K_HEAP_MEM_POOL_SIZE >= sizeof(struct ocpp_info) + sizeof(struct ocpp_cp_info) +
				     sizeof(struct ocpp_session),
	     "Kernel heap too small, increase CONFIG_HEAP_MEM_POOL_ADD_SIZE_OCPP");

struct ocpp_info *gctx;

static struct ocpp_msg_table pdu_msg_table[] = {
	FILL_PDU_TABLE(PDU_BOOTNOTIFICATION, "BootNotification"),
	FILL_PDU_TABLE(PDU_AUTHORIZE, "Authorize"),
	FILL_PDU_TABLE(PDU_START_TRANSACTION, "StartTransaction"),
	FILL_PDU_TABLE(PDU_STOP_TRANSACTION, "StopTransaction"),
	FILL_PDU_TABLE(PDU_HEARTBEAT, "Heartbeat"),
	FILL_PDU_TABLE(PDU_METER_VALUES, "MeterValues"),
	FILL_PDU_TABLE(PDU_CLEAR_CACHE, "ClearCache"),
	FILL_PDU_TABLE(PDU_REMOTE_START_TRANSACTION, "RemoteStartTransaction"),
	FILL_PDU_TABLE(PDU_REMOTE_STOP_TRANSACTION, "RemoteStopTransaction"),
	FILL_PDU_TABLE(PDU_GET_CONFIGURATION, "GetConfiguration"),
	FILL_PDU_TABLE(PDU_CHANGE_CONFIGURATION, "ChangeConfiguration"),
	FILL_PDU_TABLE(PDU_CHANGE_AVAILABILITY, "ChangeAvailability"),
	FILL_PDU_TABLE(PDU_UNLOCK_CONNECTOR, "UnlockConnector"),
	FILL_PDU_TABLE(PDU_RESET, "Reset"),
	FILL_PDU_TABLE(PDU_STATUS_NOTIFICATION, "StatusNotification"),
	FILL_PDU_TABLE(PDU_DATA_TRANSFER, "DataTransfer"),
};

const char *ocpp_get_pdu_literal(enum ocpp_pdu_msg pdu)
{
	if (pdu >= PDU_MSG_END) {
		return "";
	}

	return pdu_msg_table[pdu].spdu;
}

int ocpp_find_pdu_from_literal(const char *msg)
{
	struct ocpp_msg_table *mt = pdu_msg_table;
	int i;

	for (i = 0; i < PDU_MSG_END; i++) {
		if (strncmp(mt[i].spdu, msg, strlen(mt[i].spdu)) == 0) {
			break;
		}
	}

	return i;
}

void ocpp_get_utc_now(char utc[CISTR25])
{
	struct timespec ts;
	struct tm htime = {0};

	sys_clock_gettime(SYS_CLOCK_REALTIME, &ts);
	gmtime_r(&ts.tv_sec, &htime);

	snprintk(utc, CISTR25, "%04hu-%02hu-%02huT%02hu:%02hu:%02huZ",
		htime.tm_year + 1900,
		htime.tm_mon + 1,
		htime.tm_mday,
		htime.tm_hour,
		htime.tm_min,
		htime.tm_sec);
}

bool ocpp_session_is_valid(struct ocpp_session *sh)
{
	sys_snode_t *node;
	struct ocpp_session *lsh;
	bool is_found = false;

	if (sh == NULL || gctx == NULL) {
		return is_found;
	}

	k_mutex_lock(&gctx->ilock, K_FOREVER);
	SYS_SLIST_FOR_EACH_NODE(&gctx->slist, node) {
		lsh = to_session(node);
		if (lsh == sh && !lsh->is_closing) {
			is_found = true;
			break;
		}
	}
	k_mutex_unlock(&gctx->ilock);

	return is_found;
}

static int ocpp_ws_connect_cb(int ws_sock, struct http_request *req,
			      void *user_data)
{
	struct ocpp_info *ctx = user_data;

	ctx->is_cs_offline = false;
	return 0;
}

int ocpp_notify_user(struct ocpp_info *ctx, enum ocpp_notify_reason reason,
		     union ocpp_io_value *io)
{
	int ret;

	k_mutex_lock(&ctx->cblock, K_FOREVER);
	ret = ctx->cb(reason, io, ctx->user_data);
	k_mutex_unlock(&ctx->cblock);

	return ret;
}

#if defined(CONFIG_OCPP_BASIC_AUTH)
/* RFC 7617 section 2: no control characters (0x00 to 0x1f and 0x7f) */
static bool ocpp_basic_auth_text_valid(const char *text, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		uint8_t c = (uint8_t)text[i];

		if ((c < 0x20U) || (c == 0x7fU)) {
			return false;
		}
	}

	return true;
}

/* Build the "Authorization: Basic <base64(username:password)>" header line
 * (RFC 7617) in hdr, or an empty string without a username.
 */
int ocpp_basic_auth_hdr(const struct ocpp_basic_auth *auth, char *hdr, size_t hdr_len)
{
	const size_t prefix_len = sizeof(OCPP_AUTH_HDR_PREFIX) - 1U;
	uint8_t cred[OCPP_AUTH_CRED_MAX_LEN];
	size_t user_len;
	size_t cred_len;
	size_t b64_len;
	int ret;

	if (hdr_len == 0U) {
		return -ENOMEM;
	}

	hdr[0] = '\0';

	if (auth->username == NULL) {
		return 0;
	}

	user_len = strlen(auth->username);
	if ((user_len == 0U) || (user_len > OCPP_AUTH_USERNAME_MAX_LEN) ||
	    (strchr(auth->username, ':') != NULL) ||
	    !ocpp_basic_auth_text_valid(auth->username, user_len)) {
		return -EINVAL;
	}

	/* At least 16 bytes (A00.FR.205 of the OCPP 1.6 security whitepaper).
	 * Any byte is accepted: OCPP-J 1.6 (6.2.2) sends the key as it is.
	 */
	if ((auth->password == NULL) || (auth->password_len < OCPP_AUTH_PASSWORD_MIN_LEN) ||
	    (auth->password_len > OCPP_AUTH_PASSWORD_MAX_LEN)) {
		return -EINVAL;
	}

	cred_len = user_len + 1U + auth->password_len;
	b64_len = 4U * ((cred_len + 2U) / 3U);
	if (hdr_len < (prefix_len + b64_len + sizeof(OCPP_AUTH_HDR_SUFFIX))) {
		return -ENOMEM;
	}

	(void)memcpy(cred, (const uint8_t *)auth->username, user_len);
	cred[user_len] = (uint8_t)':';
	(void)memcpy(&cred[user_len + 1U], auth->password, auth->password_len);

	(void)memcpy(hdr, OCPP_AUTH_HDR_PREFIX, prefix_len);
	ret = base64_encode((uint8_t *)&hdr[prefix_len], b64_len + 1U, &b64_len,
			    cred, cred_len);
	if (ret < 0) {
		hdr[0] = '\0';
		return ret;
	}

	(void)memcpy(&hdr[prefix_len + b64_len], OCPP_AUTH_HDR_SUFFIX,
		     sizeof(OCPP_AUTH_HDR_SUFFIX));

	return 0;
}
#endif /* CONFIG_OCPP_BASIC_AUTH */

static int ocpp_connect_to_cs(struct ocpp_info *ctx)
{
	int ret;
	struct websocket_request config = {0};
	struct ocpp_upstream_info *ui = &ctx->ui;
	struct net_sockaddr_storage addr_buf = { 0 };
	struct net_sockaddr *addr = net_sad(&addr_buf);
	int addr_size;

	if (ui->csi.sa_family == NET_AF_INET) {
#if defined(CONFIG_NET_IPV4)
		addr_size = sizeof(struct net_sockaddr_in);
		addr->sa_family = ui->csi.sa_family;
		net_sin(addr)->sin_port = net_htons(ui->csi.port);
		zsock_inet_pton(addr->sa_family, ui->csi.cs_ip,
				&net_sin(addr)->sin_addr);
#else
		return -EAFNOSUPPORT;
#endif
	} else {
#if defined(CONFIG_NET_IPV6)
		addr_size = sizeof(struct net_sockaddr_in6);
		addr->sa_family = ui->csi.sa_family;
		net_sin6(addr)->sin6_port = net_htons(ui->csi.port);
		zsock_inet_pton(addr->sa_family, ui->csi.cs_ip,
				&net_sin6(addr)->sin6_addr);
#else
		return -EAFNOSUPPORT;
#endif
	}

	/* The websocket sends its close frame on tcpsock, so drop it before
	 * the fd is closed and handed out again to the new socket.
	 */
	k_mutex_lock(&ui->ws_txlock, K_FOREVER);
	if (ui->wssock >= 0) {
		websocket_disconnect(ui->wssock);
		ui->wssock = -1;
	}

	if (ui->tcpsock >= 0) {
		zsock_close(ui->tcpsock);
	}
	k_mutex_unlock(&ui->ws_txlock);

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	ui->tcpsock = zsock_socket(ui->csi.sa_family, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_3);
	if (ui->tcpsock < 0) {
		ret = -errno;
		LOG_ERR("Failed to create TLS socket: %d", ret);
		return ret;
	}

	ret = zsock_setsockopt(ui->tcpsock, SOL_TLS, TLS_SEC_TAG_LIST, ui->csi.creds.sec_tag_list,
			       ui->csi.creds.sec_tag_list_size);
	if (ret < 0) {
		ret = -errno;
		LOG_ERR("Failed to set TLS_SEC_TAG_LIST: %d", ret);
		zsock_close(ui->tcpsock);
		ui->tcpsock = -1;
		return ret;
	}

	ret = zsock_setsockopt(ui->tcpsock, SOL_TLS, TLS_HOSTNAME, ui->csi.creds.tls_hostname,
			       ui->csi.creds.tls_hostname_size);
	if (ret < 0) {
		ret = -errno;
		LOG_ERR("Failed to set %s: %d", ui->csi.creds.tls_hostname, ret);
		zsock_close(ui->tcpsock);
		ui->tcpsock = -1;
		return ret;
	}
#else
	ui->tcpsock = zsock_socket(ui->csi.sa_family, NET_SOCK_STREAM,
				   NET_IPPROTO_TCP);
	if (ui->tcpsock < 0) {
		return -errno;
	}
#endif

	ret = zsock_connect(ui->tcpsock, addr, addr_size);
	if (ret < 0 && errno != EALREADY && errno != EISCONN) {
		LOG_ERR("tcp socket connect fail %d %d", ret, errno);
		return ret;
	}

	if (ui->wssock < 0) {
		char buf[128];
		char const *optional_hdr[] = {
					"Sec-WebSocket-Protocol: ocpp1.6\r\n",
					NULL,
					NULL };

#if defined(CONFIG_OCPP_BASIC_AUTH)
		if (ui->auth_hdr[0] != '\0') {
			optional_hdr[1] = ui->auth_hdr;
		}
#endif
		snprintk(buf, sizeof(buf), "%s:%u", ui->csi.cs_ip, ui->csi.port);
		config.url = ui->csi.ws_url;
		config.host = buf;
		config.tmp_buf = ui->wsrecv_buf;
		config.tmp_buf_len = sizeof(ui->wsrecv_buf);
		config.cb = ocpp_ws_connect_cb;
		config.optional_headers = optional_hdr;

		ret = websocket_connect(ui->tcpsock, &config,
					OCPP_WS_TIMEOUT, ctx);
		if (ret < 0) {
			LOG_ERR("Websocket connect fail %d", ret);
			return ret;
		}
		k_mutex_lock(&ui->ws_txlock, K_FOREVER);
		ui->wssock = ret;
		k_mutex_unlock(&ui->ws_txlock);
	}

	LOG_DBG("WS connect success %d", ui->wssock);
	return 0;
}

static inline void bootnotification_free_resource(struct ocpp_cp_info *cpi)
{
	free(cpi->model);
	free(cpi->vendor);
	free(cpi->sl_no);
	free(cpi->box_sl_no);
	free(cpi->fw_ver);
	free(cpi->iccid);
	free(cpi->imsi);
	free(cpi->meter_sl_no);
	free(cpi->meter_type);
	k_free(cpi);
}

static void ocpp_internal_handler(void *p1, void *p2, void *p3)
{
	struct ocpp_info *ctx = p1;
	struct ocpp_cp_info *cpi = p2;
	ocpp_session_handle_t sh;
	struct internal_msg msg = {0};
	int ret;
	int i;

	/* open internal session */
	ocpp_session_open(&sh);

	while (!k_msgq_get(ctx->msgq, &msg, K_FOREVER)) {
		switch (msg.msgtype) {
		case PDU_BOOTNOTIFICATION:

			if (!ctx->is_cs_offline && cpi) {
				ret = ocpp_boot_notification(sh, cpi);
				if (ret == 0) {
					bootnotification_free_resource(cpi);
					cpi = NULL;
					ctx->state = CP_STATE_READY;
				}
			}

			k_timer_start(&ctx->hb_timer,
				      K_SECONDS(ctx->hb_sec),
				      K_NO_WAIT);
			break;

		case PDU_METER_VALUES:
		{
			union ocpp_io_value io;
			sys_snode_t *node, *next;
			struct ocpp_session *lsh;

			/* The send drops ilock and can block, so the session is
			 * pinned with is_busy to stop ocpp_session_close() from
			 * freeing it mid-walk. Concurrent close of any other session
			 * cannot leave the walk on a freed node.
			 */
			k_mutex_lock(&ctx->ilock, K_FOREVER);
			node = sys_slist_peek_head(&ctx->slist);
			while (node != NULL) {
				lsh = to_session(node);
				if (lsh == sh || !lsh->is_active) {
					node = sys_slist_peek_next(node);
					continue;
				}

				lsh->is_busy = true;
				k_mutex_unlock(&ctx->ilock);
				io.meter_val.id_con = lsh->idcon;
				for (i = 0; i < OCPP_OMM_END; i++) {
					bool active;

					io.meter_val.mes = i;
					ret = ocpp_notify_user(ctx, OCPP_USR_GET_METER_VALUE,
							       &io);
					if (ret < 0) {
						continue;
					}

					k_mutex_lock(&ctx->ilock, K_FOREVER);
					active = lsh->is_active;
					k_mutex_unlock(&ctx->ilock);
					if (!active) {
						break;
					}

					ocpp_meter_values(lsh, i,
							  io.meter_val.val);
				}
				k_mutex_lock(&ctx->ilock, K_FOREVER);
				next = sys_slist_peek_next(node);
				lsh->is_busy = false;
				if (lsh->is_closing) {
					sys_slist_find_and_remove(&ctx->slist, node);
					k_free(lsh);
				}
				node = next;
			}
			k_mutex_unlock(&ctx->ilock);
			break;
		}
		case PDU_HEARTBEAT:
			ocpp_heartbeat(sh);
			/* adjust local time with cs time ! */
			k_timer_start(&ctx->hb_timer,
				      K_SECONDS(ctx->hb_sec),
				      K_NO_WAIT);
			break;

		case PDU_CS_ONLINE:
			/* check offline msg and do nothing on empty
			 * else read msg and send to server
			 */
			break;

		case PDU_REMOTE_START_TRANSACTION:
			ocpp_notify_user(ctx, OCPP_USR_START_CHARGING, &msg.usr);
			break;

		case PDU_REMOTE_STOP_TRANSACTION:
			ocpp_notify_user(ctx, OCPP_USR_STOP_CHARGING, &msg.usr);
			break;

		case PDU_UNLOCK_CONNECTOR:
			ocpp_notify_user(ctx, OCPP_USR_UNLOCK_CONNECTOR, &msg.usr);
			break;

		default:
			break;
		}
	}
}

static void ocpp_session_set_resp(struct ocpp_info *ctx, struct ocpp_session *sh, int status,
				  int *idtxn)
{
	k_mutex_lock(&ctx->ilock, K_FOREVER);
	if (ocpp_session_is_valid(sh)) {
		sh->resp_status = status;
		if (idtxn != NULL) {
			sh->idtxn = *idtxn;
		}
	}
	k_mutex_unlock(&ctx->ilock);
}

static int ocpp_process_server_msg(struct ocpp_info *ctx)
{
	struct ocpp_session *sh = NULL;
	struct ocpp_upstream_info *ui = &ctx->ui;
	char *buf, *tmp;
	char uid[128];
	int ret, idtxn, pdu, i;
	bool is_rsp;
	struct internal_msg msg;

	ret = parse_rpc_msg(ui->recv_buf, sizeof(ui->recv_buf),
			    uid, sizeof(uid), &pdu, &is_rsp);
	if (ret < 0) {
		return ret;
	}

	if (is_rsp) {
		buf = strtok_r(uid, "-", &tmp);
		/* strtok_r returns NULL when no '-' is present; atoi(NULL) is UB. */
		if (buf == NULL) {
			return -EINVAL;
		}
		sh = (struct ocpp_session *)(uintptr_t)atoi(buf);

		buf = strtok_r(NULL, "-", &tmp);
		if (buf == NULL) {
			return -EINVAL;
		}
		pdu = atoi(buf);

		if (!ocpp_session_is_valid(sh)) {
			sh = NULL;
		}
	}

	if (pdu >= PDU_MSG_END) {
		return -EINVAL;
	}

	switch (pdu) {
	char skey[CISTR50 + 1];

	case PDU_BOOTNOTIFICATION:
	{
		struct boot_notif binfo;

		ret = ctx->pfn->bootnotif(ui->recv_buf, &binfo);
		if (ret == 0 && sh != NULL) {
			ocpp_session_set_resp(ctx, sh, binfo.status, NULL);
			ctx->hb_sec = binfo.interval;
		}
		break;
	}
	case PDU_AUTHORIZE:
	case PDU_STOP_TRANSACTION:
	{
		struct ocpp_idtag_info idinfo = {0};

		if (sh == NULL) {
			break;
		}

		ret = ctx->pfn->authorize(ui->recv_buf, &idinfo);
		if (ret == 0) {
			ocpp_session_set_resp(ctx, sh, idinfo.auth_status, NULL);
		}
		break;
	}
	case PDU_START_TRANSACTION:
	{
		struct ocpp_idtag_info idinfo = {0};
		if (sh == NULL) {
			break;
		}

		ret = ctx->pfn->start_txn(ui->recv_buf, &idtxn, &idinfo);
		if (ret == 0) {
			ocpp_session_set_resp(ctx, sh, idinfo.auth_status, &idtxn);
		}
		break;
	}
	case PDU_GET_CONFIGURATION:
		memset(skey, 0, sizeof(skey));

		ret = ctx->pfn->getconfig(ui->recv_buf, skey);
		if (ret != 0) {
			break;
		}

		if (*skey != 0) {
			enum ocpp_key key;

			key = ocpp_key_to_cfg(skey);
			ocpp_get_configuration(key, ctx, uid);
		} else {
			for (i = 0; i < OCPP_CFG_END; i++) {
				ocpp_get_configuration(i, ctx, uid);
			}
		}

		break;

	case PDU_CHANGE_CONFIGURATION:
	{
		char sval[CISTR500 + 1] = {0};

		memset(skey, 0, sizeof(skey));
		ret = ctx->pfn->changeconfig(ui->recv_buf, skey, sval);
		if (ret < 0) {
			break;
		}

		ocpp_change_configuration(skey, ctx, sval, uid);
		break;
	}
	case PDU_HEARTBEAT:
		/* todo : sync time */
		break;

	case PDU_REMOTE_START_TRANSACTION:
		memset(&msg, 0, OCPP_INTERNAL_MSG_SIZE);
		msg.msgtype = PDU_REMOTE_START_TRANSACTION;

		ret = ctx->pfn->remote_start_txn(ui->recv_buf, &msg.usr.start_charge.id_con,
						 msg.usr.start_charge.idtag);
		if (ret < 0) {
			break;
		}

		ocpp_remote_start_transaction(ctx, &msg, uid);
		break;

	case PDU_REMOTE_STOP_TRANSACTION:
		memset(&msg, 0, OCPP_INTERNAL_MSG_SIZE);
		msg.msgtype = PDU_REMOTE_STOP_TRANSACTION;

		ret = ctx->pfn->remote_stop_txn(ui->recv_buf, &idtxn);
		if (ret < 0) {
			break;
		}

		ocpp_remote_stop_transaction(ctx, &msg, idtxn, uid);
		break;

	case PDU_UNLOCK_CONNECTOR:
		memset(&msg, 0, OCPP_INTERNAL_MSG_SIZE);
		msg.msgtype = PDU_UNLOCK_CONNECTOR;

		ret = ctx->pfn->unlock_connector(ui->recv_buf, &msg.usr.unlock_con.id_con);
		if (ret < 0) {
			break;
		}

		ocpp_unlock_connector(ctx, &msg, uid);
		break;

	case PDU_RESET:
		memset(&msg, 0, OCPP_INTERNAL_MSG_SIZE);
		msg.msgtype = PDU_RESET;

		ret = ctx->pfn->reset(ui->recv_buf, &msg.usr.reset.type);
		ocpp_reset(ctx, ret < 0 ? NULL : &msg, uid);
		break;

	case PDU_CHANGE_AVAILABILITY:
		memset(&msg, 0, OCPP_INTERNAL_MSG_SIZE);
		msg.msgtype = PDU_CHANGE_AVAILABILITY;

		ret = ctx->pfn->change_availability(ui->recv_buf, &msg.usr.change_avail.id_con,
						    &msg.usr.change_avail.type);
		ocpp_change_availability(ctx, ret < 0 ? NULL : &msg, uid);
		break;

	case PDU_CLEAR_CACHE:
		ocpp_clear_cache(ctx, uid);
		break;

	case PDU_DATA_TRANSFER:
		memset(&msg, 0, OCPP_INTERNAL_MSG_SIZE);
		msg.msgtype = PDU_DATA_TRANSFER;

		ret = ctx->pfn->data_transfer(ui->recv_buf, &msg.usr.data_transfer.vendor_id,
					      &msg.usr.data_transfer.msg_id,
					      &msg.usr.data_transfer.data);
		ocpp_data_transfer(ctx, ret < 0 ? NULL : &msg, uid);
		break;

	case PDU_METER_VALUES:
	default:
		break;
	}

	if (is_rsp) {
		k_poll_signal_raise(&ui->ws_rspsig, 0);
	}
	return 0;
}

#define TCP_CONNECT_AFTER 20 /* fixme arbitrary */
static void ocpp_wsreader(void *p1, void *p2, void *p3)
{
	struct ocpp_info *ctx = p1;
	struct ocpp_upstream_info *ui = &ctx->ui;
	struct zsock_pollfd tcpfd;
	union ocpp_keyval *val;
	int64_t last_ping = 0;
	int ret;
	uint8_t retry_cnt = 0;

	ctx->is_cs_offline = true;
	tcpfd.events = ZSOCK_POLLIN;

	while (1) {

		if (ctx->is_cs_offline) {
			if ((retry_cnt++ % TCP_CONNECT_AFTER) == 0) {
				k_mutex_lock(&ctx->ilock, K_FOREVER);
				ret = ocpp_connect_to_cs(ctx);
				k_mutex_unlock(&ctx->ilock);

				if (ret != 0) {
					continue;
				}
				last_ping = k_uptime_get();
			} else {
				/* delay reconnection attempt */
				k_msleep(200);
				continue;
			}
		}

		/* Keep the link alive with a websocket ping at the configured
		 * interval. An idle connection can be dropped silently by a NAT
		 * or the server, and poll() does not report that. A failed ping
		 * tells us the link is gone so we can reconnect.
		 */
		val = ocpp_get_key_val(CFG_WEBSOCK_PING_INTERVAL);
		if (val != NULL && val->ival > 0 &&
		    (k_uptime_get() - last_ping) >= ((int64_t)val->ival * MSEC_PER_SEC)) {
			ret = ocpp_ws_send(ctx, NULL, 0, WEBSOCKET_OPCODE_PING, 100);
			last_ping = k_uptime_get();
			if (ret < 0) {
				ctx->is_cs_offline = true;
				continue;
			}
		}

		tcpfd.fd = ui->tcpsock;
		ret = zsock_poll(&tcpfd, 1, 200);
		if (ret <= 0) {
			continue;
		}

		if ((tcpfd.revents & ZSOCK_POLLERR) ||
		    (tcpfd.revents & ZSOCK_POLLNVAL)) {
			LOG_ERR("poll err %d", tcpfd.revents);
			ctx->is_cs_offline = true;
			continue;
		}

		if (tcpfd.revents & ZSOCK_POLLIN) {
			struct ocpp_wamp_rpc_msg rcv = {0};
			uint32_t msg_type;

			rcv.ctx = ctx;
			rcv.msg = ui->recv_buf;
			rcv.sndlock = &ui->ws_sndlock;
			rcv.msg_len = sizeof(ui->recv_buf);

			memset(ui->recv_buf, 0, rcv.msg_len);
			ret = ocpp_receive_from_server(&rcv, &msg_type, 200);

			if (ret < 0) {
				if (ret == -ENOTCONN) {
					ctx->is_cs_offline = true;
				}
				continue;
			}

			if (msg_type & WEBSOCKET_FLAG_PING) {
				ocpp_ws_send(ctx, NULL, 0,
					     WEBSOCKET_OPCODE_PONG, 100);
			} else if (msg_type & WEBSOCKET_FLAG_CLOSE) {
				ctx->is_cs_offline = true;
			} else {
				ocpp_process_server_msg(ctx);
			}

		}

		if (tcpfd.revents & ZSOCK_POLLHUP) {
			LOG_ERR("poll err %d", tcpfd.revents);
			ctx->is_cs_offline = true;
		}
	}
}

int ocpp_upstream_init(struct ocpp_info *ctx, struct ocpp_cs_info *csi)
{
	struct ocpp_upstream_info *ui = &ctx->ui;
#if defined(CONFIG_OCPP_BASIC_AUTH)
	int ret;
#endif

	LOG_INF("upstream init");

#if defined(CONFIG_OCPP_BASIC_AUTH)
	ret = ocpp_basic_auth_hdr(&csi->auth, ui->auth_hdr, sizeof(ui->auth_hdr));
	if (ret < 0) {
		LOG_ERR("Failed to set the basic authentication: %d", ret);
		return ret;
	}
#else
	if (csi->auth.username != NULL) {
		LOG_ERR("Basic authentication needs CONFIG_OCPP_BASIC_AUTH");
		return -ENOTSUP;
	}
#endif

	ui->csi.ws_url = strdup(csi->ws_url);
	ui->csi.cs_ip = strdup(csi->cs_ip);
	ui->csi.port = csi->port;
	ui->csi.sa_family = csi->sa_family;
#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	ui->csi.creds.sec_tag_list = csi->creds.sec_tag_list;
	ui->csi.creds.sec_tag_list_size = csi->creds.sec_tag_list_size;
	ui->csi.creds.tls_hostname = csi->creds.tls_hostname;
	ui->csi.creds.tls_hostname_size = csi->creds.tls_hostname_size;
#endif
	ui->tcpsock = -1;

	k_mutex_init(&ui->ws_sndlock);
	k_mutex_init(&ui->ws_txlock);
	k_poll_signal_init(&ui->ws_rspsig);
	ui->wssock = -1;

	/* keep last, ocpp_init() frees ctx if this function fails */
	k_thread_create(&ui->tinfo, ocpp_wsreader_stack,
			CONFIG_OCPP_WSREADER_THREAD_STACKSIZE,
			ocpp_wsreader, ctx, NULL, NULL,
			OCPP_UPSTREAM_PRIORITY,	0, K_MSEC(100));

	return 0;
}

static void timer_heartbeat_cb(struct k_timer *t)
{
	struct ocpp_info *ctx;
	struct internal_msg msg = {PDU_HEARTBEAT};

	ctx = k_timer_user_data_get(t);
	if (ctx->state == CP_STATE_BOOTNOTIF) {
		msg.msgtype = PDU_BOOTNOTIFICATION;
	}

	k_msgq_put(ctx->msgq, &msg, K_NO_WAIT);
}

static void timer_meter_cb(struct k_timer *t)
{
	struct ocpp_info *ctx;
	struct internal_msg msg = {PDU_METER_VALUES};

	ctx = k_timer_user_data_get(t);

	k_msgq_put(ctx->msgq, &msg, K_NO_WAIT);
}

static inline void bootnotification_fill_resource(struct ocpp_cp_info *cp,
						  struct ocpp_cp_info *cpi,
						  struct ocpp_info *ctx)
{
	struct k_timer *hbt = &ctx->hb_timer;

	cp->model = strdup(cpi->model);
	cp->vendor = strdup(cpi->vendor);
	if (cpi->sl_no != NULL) {
		cp->sl_no = strdup(cpi->sl_no);
	}

	if (cpi->box_sl_no != NULL) {
		cp->box_sl_no = strdup(cpi->box_sl_no);
	}

	if (cpi->fw_ver != NULL) {
		cp->fw_ver = strdup(cpi->fw_ver);
	}

	if (cpi->iccid != NULL) {
		cp->iccid = strdup(cpi->iccid);
	}

	if (cpi->imsi != NULL) {
		cp->imsi = strdup(cpi->imsi);
	}

	if (cpi->meter_sl_no != NULL) {
		cp->meter_sl_no = strdup(cpi->meter_sl_no);
	}

	if (cpi->meter_type != NULL) {
		cp->meter_type = strdup(cpi->meter_type);
	}

	ctx->state = CP_STATE_BOOTNOTIF;
	ctx->hb_sec = 10;
	k_timer_start(hbt, K_SECONDS(1), K_NO_WAIT);
}

int ocpp_session_open(ocpp_session_handle_t *hndl)
{
	struct ocpp_session *sh;

	if (hndl == NULL) {
		return -EINVAL;
	}

	if (gctx == NULL) {
		return -ENODEV;
	}

	sh = (struct ocpp_session *)k_calloc(1, sizeof(struct ocpp_session));
	if (sh == NULL) {
		return -ENOMEM;
	}

	sh->is_active = false;
	sh->idcon = INVALID_CONN_ID;
	sh->idtxn = INVALID_TXN_ID;
	sh->ctx = gctx;

	k_mutex_lock(&gctx->ilock, K_FOREVER);
	sys_slist_append(&gctx->slist, &sh->node);
	k_mutex_unlock(&gctx->ilock);

	*hndl = (void *)sh;

	return 0;
}

void ocpp_session_close(ocpp_session_handle_t hndl)
{
	struct ocpp_session *sh = (struct ocpp_session *)hndl;
	sys_snode_t *prev;

	if (sh == NULL || gctx == NULL) {
		return;
	}

	k_mutex_lock(&gctx->ilock, K_FOREVER);
	if (!sys_slist_find(&gctx->slist, &sh->node, &prev)) {
		k_mutex_unlock(&gctx->ilock);
		return;
	}

	if (sh->is_busy) {
		sh->is_active = false;
		sh->is_closing = true;
		k_mutex_unlock(&gctx->ilock);
		return;
	}

	sys_slist_remove(&gctx->slist, prev, &sh->node);
	k_mutex_unlock(&gctx->ilock);
	k_free(sh);
}

int ocpp_init(struct ocpp_cp_info *cpi,
	      struct ocpp_cs_info *csi,
	      ocpp_user_notify_callback_t cb,
	      void *user_data)
{
	struct ocpp_info *ctx;
	struct ocpp_cp_info *cp;
	union ocpp_keyval val;
	int ret;

	if (cpi == NULL ||
	    cpi->model == NULL ||
	    cpi->vendor == NULL ||
	    csi == NULL ||
	    csi->cs_ip == NULL ||
	    csi->ws_url == NULL ||
	    cb == NULL ||
	    cpi->num_of_con < 1) {
		return -EINVAL;
	}

	ctx = (struct ocpp_info *)k_calloc(1, sizeof(struct ocpp_info));
	if (ctx == NULL) {
		return -ENOMEM;
	}

	gctx = ctx;
	k_mutex_init(&ctx->ilock);
	k_mutex_init(&ctx->cblock);
	sys_slist_init(&ctx->slist);
	ocpp_parser_init(&ctx->cfn, &ctx->pfn);

	ctx->state = CP_STATE_INIT;
	ctx->msgq = &ocpp_iq;

	k_timer_init(&ctx->hb_timer, timer_heartbeat_cb, NULL);
	k_timer_user_data_set(&ctx->hb_timer, ctx);
	k_timer_init(&ctx->mtr_timer, timer_meter_cb, NULL);
	k_timer_user_data_set(&ctx->mtr_timer, ctx);
	atomic_set(&ctx->mtr_timer_ref_cnt, 0);

	ctx->user_data = user_data;
	ctx->cb = cb;
	val.ival = cpi->num_of_con;
	ocpp_set_cfg_val(CFG_NO_OF_CONNECTORS, &val);

	/* free after success of bootnotification to CS */
	cp = (struct ocpp_cp_info *)k_calloc(1, sizeof(struct ocpp_cp_info));
	if (cp == NULL) {
		ret = -ENOMEM;
		goto out;
	}

	ret = ocpp_upstream_init(ctx, csi);
	if (ret < 0) {
		LOG_ERR("ocpp upstream init fail %d", ret);
		k_free(cp);
		goto out;
	}

	bootnotification_fill_resource(cp, cpi, ctx);

	k_thread_create(&ctx->tinfo, ocpp_int_handler_stack,
			CONFIG_OCPP_INT_THREAD_STACKSIZE,
			ocpp_internal_handler, ctx,
			cp, NULL, OCPP_UPSTREAM_PRIORITY,
			0, K_NO_WAIT);

	LOG_INF("ocpp init success");
	return 0;

out:
	gctx = NULL;
	k_free(ctx);
	return ret;
}
