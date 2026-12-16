/*
 * SPDX-FileCopyrightText: 2017-2018 Freie Universität Berlin
 * SPDX-License-Identifier: LGPL-2.1-only
 */

/**
 * @ingroup     sys_shell_commands
 * @{
 *
 * @file
 * @brief       Shell commands for the cord_ep module
 *
 * @author      Hauke Petersen <hauke.petersen@fu-berlin.de>
 *
 * @}
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "modules.h"
#include "net/cord/config.h"
#include "net/cord/ep.h"
#include "net/gnrc/netif.h"
#include "net/ipv6/addr.h"
#include "net/sock/util.h"
#include "shell.h"
#include "uri_parser.h"

#if IS_USED(MODULE_UNICOAP)
#include "net/unicoap.h"
#define _CORD_COAP_PORT     UNICOAP_DEFAULT_COAP_PORT
#else
#include "net/nanocoap.h"
#define _CORD_COAP_PORT     COAP_PORT
#endif

static int _make_sock_ep(sock_udp_ep_t *ep, const char *addr)
{
    ipv6_addr_t v6;

    memset(ep, 0, sizeof(*ep));
    if (ipv6_addr_from_str(&v6, addr) != NULL) {
        ep->family = AF_INET6;
        ep->netif = SOCK_ADDR_ANY_NETIF;
        ep->port = _CORD_COAP_PORT;
        memcpy(ep->addr.ipv6, v6.u8, sizeof(ep->addr.ipv6));
    }
    else if (sock_udp_name2ep(ep, addr) < 0) {
        return -1;
    }
    /* if netif not specified in addr */
    if ((ep->netif == SOCK_ADDR_ANY_NETIF) && (gnrc_netif_numof() == 1)) {
        /* assign the single interface found in gnrc_netif_numof() */
        ep->netif = (uint16_t)gnrc_netif_iter(NULL)->pid;
    }
    ep->family = AF_INET6;
    if (ep->port == 0) {
        ep->port = _CORD_COAP_PORT;
    }
    return 0;
}

static int _cord_ep_handler(int argc, char **argv)
{
    int res;

    if ((argc > 1) && (strcmp(argv[1], "register") == 0)) {
        if (argc < 3) {
            sock_udp_ep_t remote;
            char regif[CONFIG_CORD_URI_MAX];

            puts("Auto-discovering RD and registering...");
            if ((cord_ep_discover_rd(&remote, regif, sizeof(regif)) != CORD_EP_OK) ||
                (cord_ep_register(&remote, regif) != CORD_EP_OK)) {
                puts("failure: registration failed");
                return 1;
            }
            puts("registration successful\n");
            cord_ep_dump_status();
            return 0;
        }

        uri_parser_result_t uri_result;
        if (uri_parser_process_string(&uri_result, argv[2]) != 0) {
            puts("error: unable to parse uri");
            return 1;
        }
        sock_udp_ep_t remote = { 0 };
        remote.family = AF_INET6;
        remote.netif = SOCK_ADDR_ANY_NETIF;
        remote.port = uri_result.port;

        if ((uri_result.scheme_len == 4) &&
            (strncmp(uri_result.scheme, "coap", 4) == 0)) {
            if (uri_result.port == 0) {
                remote.port = _CORD_COAP_PORT;
            }
        }
        else {
            puts("error: Only coap schemes are supported");
            return 1;
        }

        if (uri_result.ipv6addr == NULL) {
            puts("error: Only ipv6 addresses are supported");
            return 1;
        }

        if (!ipv6_addr_from_buf((ipv6_addr_t *)&remote.addr.ipv6,
                                uri_result.ipv6addr, uri_result.ipv6addr_len)) {
            puts("error: IPv6 address malformed");
            return 1;
        }

        if (ipv6_addr_is_link_local((const ipv6_addr_t *)&remote.addr.ipv6) &&
            (gnrc_netif_numof() == 1)) {
            remote.netif = (uint16_t)gnrc_netif_iter(NULL)->pid;
        }

        puts("Registering with RD now, this may take a short while...");
        if (cord_ep_register(&remote, uri_result.path) != CORD_EP_OK) {
            puts("failure: registration failed");
        }
        else {
            puts("registration successful\n");
            cord_ep_dump_status();
        }
    }
    else if ((argc > 1) && (strcmp(argv[1], "discover") == 0)) {
        char regif[CONFIG_CORD_URI_MAX];
        sock_udp_ep_t remote;

        if (argc < 3) {
            puts("Auto-discovering RD...");
            if (cord_ep_discover_rd(&remote, regif, sizeof(regif)) == CORD_EP_OK) {
                char addr[IPV6_ADDR_MAX_STR_LEN];
                ipv6_addr_to_str(addr, (const ipv6_addr_t *)remote.addr.ipv6,
                                 sizeof(addr));
                printf("discovered RD at coap://[%s]:%u%s\n",
                       addr, (unsigned)remote.port, regif);
            }
            else {
                puts("error: unable to discover RD");
            }
            return 0;
        }
        if (_make_sock_ep(&remote, argv[2]) < 0) {
            printf("error: unable to parse address\n");
            return 1;
        }
        if (cord_ep_discover_regif(&remote, regif, sizeof(regif)) == CORD_EP_OK) {
            printf("the registration interface is '%s'\n", regif);
        }
        else {
            printf("error: unable to discover registration interface\n");
        }
    }
    else if ((argc > 1) && (strcmp(argv[1], "update") == 0)) {
        res = cord_ep_update();
        if (res == CORD_EP_OK) {
            puts("RD update successful");
        }
        else if (res == CORD_EP_NORD) {
            puts("error: not associated with any RD");
        }
        else if (res == CORD_EP_TIMEOUT) {
            puts("error: unable to reach RD - dropped association");
        }
        else {
            puts("error: RD update failed");
        }
    }
    else if ((argc > 1) && (strcmp(argv[1], "remove") == 0)) {
        res = cord_ep_remove();
        if (res == CORD_EP_OK) {
            puts("node successfully removed from RD");
        }
        else if (res == CORD_EP_NORD) {
            puts("error: not associated with any RD");
        }
        else if (res == CORD_EP_TIMEOUT) {
            puts("error: unable to reach RD - remove association only locally");
        }
        else {
            puts("error: unable to remove node from RD");
        }
    }
    else if ((argc > 1) && (strcmp(argv[1], "info") == 0)) {
        cord_ep_dump_status();
    }
    else {
        printf("usage: %s <register [uri]|discover [addr]|update|remove|info>\n",
               argv[0]);
        return 1;
    }

    return 0;
}

SHELL_COMMAND(cord_ep, "Resource directory endpoint commands", _cord_ep_handler);
