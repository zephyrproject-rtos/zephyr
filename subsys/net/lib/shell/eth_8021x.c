/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_shell);

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_8021x.h>
#include <zephyr/shell/shell.h>

#include "net_shell_private.h"

#if defined(CONFIG_NET_ETHERNET_8021X)

#define ETH_8021X_STR_MAX  64U
#define ETH_8021X_TAGS_MAX 4U

/* Configuration of a supplicant enabled from the shell. It has to outlive the command. */
struct eth_8021x_shell_config {
	struct net_if *iface;
	struct net_eth_8021x_config cfg;
	char identity[ETH_8021X_STR_MAX];
	char server_name[ETH_8021X_STR_MAX];
	sec_tag_t sec_tags[ETH_8021X_TAGS_MAX];
};

static struct eth_8021x_shell_config *eth_8021x_config_get(const struct net_if *iface)
{
	/* The shell keeps the configuration of one supplicant at a time */
	static struct eth_8021x_shell_config eth_8021x_configs[1];

	ARRAY_FOR_EACH_PTR(eth_8021x_configs, config) {
		struct net_eth_8021x_status status;

		/* The supplicant may have been disabled behind the back of the shell */
		if (config->iface != NULL &&
		    net_eth_8021x_status_get(config->iface, &status) == -ENOENT) {
			config->iface = NULL;
		}

		if (config->iface == iface) {
			return config;
		}
	}

	return NULL;
}

static const char *eth_8021x_state_str(enum net_eth_8021x_state state)
{
	switch (state) {
	case NET_ETH_8021X_DISCONNECTED:
		return "disconnected";
	case NET_ETH_8021X_CONNECTING:
		return "connecting";
	case NET_ETH_8021X_AUTHENTICATING:
		return "authenticating";
	case NET_ETH_8021X_AUTHENTICATED:
		return "authenticated";
	case NET_ETH_8021X_HELD:
		return "held";
	case NET_ETH_8021X_LOGOFF:
		return "logged off";
	default:
		return "unknown";
	}
}

static const char *eth_8021x_port_str(const struct net_eth_8021x_status *status)
{
	if (!status->authorized) {
		return "unauthorized";
	}

	return status->authenticated ? "authorized" : "authorized, no authenticator";
}

static void eth_8021x_status_cb(struct net_if *iface, void *user_data)
{
	struct net_shell_user_data *data = user_data;
	const struct shell *sh = data->sh;
	int *count = data->user_data;
	struct net_eth_8021x_status status;

	if (net_eth_8021x_status_get(iface, &status) < 0) {
		return;
	}

	if (*count == 0) {
		PR("Interface  State           Port\n");
	}

	PR("%-9d  %-14s  %s\n", net_if_get_by_iface(iface), eth_8021x_state_str(status.state),
	   eth_8021x_port_str(&status));

	(*count)++;
}

void eth_8021x_iface_print(const struct shell *sh, struct net_if *iface)
{
	struct net_eth_8021x_status status;

	if (net_eth_8021x_status_get(iface, &status) < 0) {
		PR("IEEE 802.1X supplicant: disabled\n");
		return;
	}

	PR("IEEE 802.1X supplicant: %s, port %s\n", eth_8021x_state_str(status.state),
	   eth_8021x_port_str(&status));
}

static struct net_if *eth_8021x_iface_get(const struct shell *sh, char *index_str)
{
	int idx = get_iface_idx(sh, index_str);
	struct net_if *iface;

	if (idx < 0) {
		return NULL;
	}

	iface = net_if_get_by_index(idx);
	if (iface == NULL) {
		PR_WARNING("No such interface in index %d\n", idx);
	}

	return iface;
}
#endif /* CONFIG_NET_ETHERNET_8021X */

static int cmd_net_8021x(const struct shell *sh, size_t argc, char *argv[])
{
#if defined(CONFIG_NET_ETHERNET_8021X)
	struct net_shell_user_data user_data;
	int count = 0;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	user_data.sh = sh;
	user_data.user_data = &count;

	net_if_foreach(eth_8021x_status_cb, &user_data);

	if (count == 0) {
		PR("No IEEE 802.1X supplicant enabled.\n");
	}
#else
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	PR_INFO("Set %s to enable %s support.\n", "CONFIG_NET_ETHERNET_8021X", "IEEE 802.1X");
#endif /* CONFIG_NET_ETHERNET_8021X */

	return 0;
}

static int cmd_net_8021x_enable(const struct shell *sh, size_t argc, char *argv[])
{
#if defined(CONFIG_NET_ETHERNET_8021X)
	struct eth_8021x_shell_config *config;
	struct net_if *iface;
	size_t arg;
	int ret;

	/* 8021x enable <index> <identity> [-u] [-n <server name>] [<sec_tag> ...] */
	iface = eth_8021x_iface_get(sh, argv[1]);
	if (iface == NULL) {
		return -ENOEXEC;
	}

	if (eth_8021x_config_get(iface) != NULL) {
		PR_WARNING("Supplicant already enabled on interface %d\n",
			   net_if_get_by_iface(iface));
		return -ENOEXEC;
	}

	config = eth_8021x_config_get(NULL);
	if (config == NULL || strlen(argv[2]) >= sizeof(config->identity)) {
		PR_WARNING("%s\n", config == NULL ? "The shell already enabled a supplicant"
						  : "Identity too long");
		return -ENOEXEC;
	}

	memset(config, 0, sizeof(*config));
	strcpy(config->identity, argv[2]);
	config->cfg.eap.identity = config->identity;
	config->cfg.eap.sec_tags = config->sec_tags;

	arg = 3;
	while (arg < argc) {
		size_t i = arg++;

		if (strcmp(argv[i], "-u") == 0) {
			config->cfg.allow_unauthenticated = true;
		} else if (strcmp(argv[i], "-n") == 0 && arg < argc &&
			   strlen(argv[arg]) < sizeof(config->server_name)) {
			strcpy(config->server_name, argv[arg]);
			config->cfg.eap.server_name = config->server_name;
			arg++;
		} else if (config->cfg.eap.sec_tag_count < ARRAY_SIZE(config->sec_tags)) {
			int err = 0;
			long tag = shell_strtol(argv[i], 0, &err);

			if (err != 0 || tag < INT_MIN || tag > INT_MAX) {
				PR_WARNING("Invalid argument %s\n", argv[i]);
				return -ENOEXEC;
			}

			config->sec_tags[config->cfg.eap.sec_tag_count++] = (sec_tag_t)tag;
		} else {
			PR_WARNING("Too many security tags\n");
			return -ENOEXEC;
		}
	}

	ret = net_eth_8021x_enable(iface, &config->cfg);
	if (ret < 0) {
		PR_WARNING("Cannot enable the supplicant on interface %d (%d)\n",
			   net_if_get_by_iface(iface), ret);
		return -ENOEXEC;
	}

	config->iface = iface;

	PR("Supplicant enabled on interface %d\n", net_if_get_by_iface(iface));
#else
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	PR_INFO("Set %s to enable %s support.\n", "CONFIG_NET_ETHERNET_8021X", "IEEE 802.1X");
#endif /* CONFIG_NET_ETHERNET_8021X */

	return 0;
}

static int cmd_net_8021x_disable(const struct shell *sh, size_t argc, char *argv[])
{
#if defined(CONFIG_NET_ETHERNET_8021X)
	struct eth_8021x_shell_config *config;
	struct net_if *iface;
	int ret;

	ARG_UNUSED(argc);

	/* 8021x disable <index> */
	iface = eth_8021x_iface_get(sh, argv[1]);
	if (iface == NULL) {
		return -ENOEXEC;
	}

	ret = net_eth_8021x_disable(iface);
	if (ret < 0) {
		PR_WARNING("Cannot disable the supplicant on interface %d (%d)\n",
			   net_if_get_by_iface(iface), ret);
		return -ENOEXEC;
	}

	config = eth_8021x_config_get(iface);
	if (config != NULL) {
		config->iface = NULL;
	}

	PR("Supplicant disabled on interface %d\n", net_if_get_by_iface(iface));
#else
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	PR_INFO("Set %s to enable %s support.\n", "CONFIG_NET_ETHERNET_8021X", "IEEE 802.1X");
#endif /* CONFIG_NET_ETHERNET_8021X */

	return 0;
}

static int cmd_net_8021x_log(const struct shell *sh, char *index_str, bool logon)
{
#if defined(CONFIG_NET_ETHERNET_8021X)
	struct net_if *iface;
	int ret;

	iface = eth_8021x_iface_get(sh, index_str);
	if (iface == NULL) {
		return -ENOEXEC;
	}

	ret = logon ? net_eth_8021x_logon(iface) : net_eth_8021x_logoff(iface);
	if (ret < 0) {
		PR_WARNING("Cannot log the supplicant %s on interface %d (%d)\n",
			   logon ? "on" : "off", net_if_get_by_iface(iface), ret);
		return -ENOEXEC;
	}

	PR("Supplicant logged %s on interface %d\n", logon ? "on" : "off",
	   net_if_get_by_iface(iface));
#else
	ARG_UNUSED(index_str);
	ARG_UNUSED(logon);

	PR_INFO("Set %s to enable %s support.\n", "CONFIG_NET_ETHERNET_8021X", "IEEE 802.1X");
#endif /* CONFIG_NET_ETHERNET_8021X */

	return 0;
}

static int cmd_net_8021x_logoff(const struct shell *sh, size_t argc, char *argv[])
{
	ARG_UNUSED(argc);

	/* 8021x logoff <index> */
	return cmd_net_8021x_log(sh, argv[1], false);
}

static int cmd_net_8021x_logon(const struct shell *sh, size_t argc, char *argv[])
{
	ARG_UNUSED(argc);

	/* 8021x logon <index> */
	return cmd_net_8021x_log(sh, argv[1], true);
}

SHELL_STATIC_SUBCMD_SET_CREATE(net_cmd_8021x,
	SHELL_CMD_ARG(enable, NULL,
		      SHELL_HELP("Enables the IEEE 802.1X supplicant on the network interface",
				 "<index> <identity> [-u] [-n <server name>] [<sec_tag> ...]\n"
				 "-u: authorize the port when there is no authenticator\n"
				 "-n: name the certificate of the server has to be issued for"),
		      cmd_net_8021x_enable, 3, 8),
	SHELL_CMD_ARG(disable, NULL,
		      SHELL_HELP("Disables the IEEE 802.1X supplicant on the network interface",
				 "<index>"),
		      cmd_net_8021x_disable, 2, 0),
	SHELL_CMD_ARG(logoff, NULL,
		      SHELL_HELP("Logs the IEEE 802.1X supplicant of the network interface off",
				 "<index>"),
		      cmd_net_8021x_logoff, 2, 0),
	SHELL_CMD_ARG(logon, NULL,
		      SHELL_HELP("Logs the IEEE 802.1X supplicant of the network interface on",
				 "<index>"),
		      cmd_net_8021x_logon, 2, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_SUBCMD_ADD((net), 8021x, &net_cmd_8021x,
		 "Show the IEEE 802.1X supplicants.",
		 cmd_net_8021x, 1, 0);
