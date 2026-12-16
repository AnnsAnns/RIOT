/*
 * SPDX-FileCopyrightText: 2017-2018 Freie Universität Berlin
 * SPDX-License-Identifier: LGPL-2.1-only
 */

/**
 * @ingroup     net_cord_ep_standalone
 * @{
 *
 * @file
 * @brief       Standalone extension for the CoRE RD endpoint implementation
 *
 * @author      Hauke Petersen <hauke.petersen@fu-berlin.de>
 *
 * @}
 */

#include <stdbool.h>
#include <stdint.h>

#include "assert.h"
#include "log.h"
#include "modules.h"
#include "msg.h"
#include "thread.h"
#include "time_units.h"
#include "ztimer.h"

#include "net/cord/config.h"
#include "net/cord/ep.h"
#include "net/cord/ep_standalone.h"

#if IS_ACTIVE(CONFIG_CORD_EP_AUTO_DISCOVER) && IS_USED(MODULE_GNRC_NETIF)
#include "net/gnrc/netif.h"
#include "net/ipv6/addr.h"
#endif

#define ENABLE_DEBUG        0
#include "debug.h"

/* stack configuration */
#if IS_USED(MODULE_UNICOAP)
#define STACKSIZE           (THREAD_STACKSIZE_DEFAULT + 1024)
#else
#define STACKSIZE           (THREAD_STACKSIZE_DEFAULT)
#endif
#define PRIO                (THREAD_PRIORITY_MAIN - 1)
#define TNAME               "cord_ep"

#define UPDATE_TIMEOUT      (0xe537)
#define DISCOVER_TIMEOUT    (0xe538)

#define TIMEOUT_MS          (CONFIG_CORD_UPDATE_INTERVAL * MS_PER_SEC)
#define RETRY_MS            (CONFIG_CORD_EP_RETRY_INTERVAL * MS_PER_SEC)
#define STARTUP_WAIT_MAX_S  (10U)

static char _stack[STACKSIZE];

static ztimer_t _timer;
static kernel_pid_t _runner_pid;
static msg_t _msg;

static cord_ep_standalone_cb_t _cb = NULL;

static void _set_timer(uint16_t type, uint32_t timeout_ms)
{
    ztimer_remove(ZTIMER_MSEC, &_timer);
    _msg.type = type;
    ztimer_set_msg(ZTIMER_MSEC, &_timer, timeout_ms, &_msg, _runner_pid);
}

static void _notify(cord_ep_standalone_event_t event)
{
    if (_cb) {
        _cb(event);
    }
}

#if IS_ACTIVE(CONFIG_CORD_EP_AUTO_DISCOVER)
#if IS_USED(MODULE_GNRC_NETIF)
static bool _has_valid_global_ipv6(void)
{
    gnrc_netif_t *netif = NULL;

    while ((netif = gnrc_netif_iter(netif)) != NULL) {
        gnrc_netif_acquire(netif);
        for (unsigned i = 0; i < CONFIG_GNRC_NETIF_IPV6_ADDRS_NUMOF; i++) {
            if ((gnrc_netif_ipv6_addr_get_state(netif, i) ==
                 GNRC_NETIF_IPV6_ADDRS_FLAGS_STATE_VALID) &&
                ipv6_addr_is_global(&netif->ipv6.addrs[i])) {
                gnrc_netif_release(netif);
                return true;
            }
        }
        gnrc_netif_release(netif);
    }
    return false;
}
#endif

static void _try_auto_register(void)
{
    sock_udp_ep_t remote;
    char regif[CONFIG_CORD_URI_MAX];

    if ((cord_ep_discover_rd(&remote, regif, sizeof(regif)) == CORD_EP_OK) &&
        (cord_ep_register(&remote, regif) == CORD_EP_OK)) {
        return;
    }
    _set_timer(DISCOVER_TIMEOUT, RETRY_MS);
}
#endif

static void *_reg_runner(void *arg)
{
    (void)arg;
    msg_t in;
    msg_t msg_q[4];

    msg_init_queue(msg_q, ARRAY_SIZE(msg_q));

    /* prepare context and message */
    _runner_pid = thread_getpid();
    _msg.type = UPDATE_TIMEOUT;

#if IS_ACTIVE(CONFIG_CORD_EP_AUTO_DISCOVER)
#if IS_USED(MODULE_GNRC_NETIF)
    /* Wait briefly for SLAAC / DAD so a global IPv6 address is valid */
    for (unsigned i = 0; i < STARTUP_WAIT_MAX_S; i++) {
        if (_has_valid_global_ipv6()) {
            break;
        }
        ztimer_sleep(ZTIMER_MSEC, MS_PER_SEC);
    }
#else
    ztimer_sleep(ZTIMER_MSEC, CORD_STARTUP_DELAY * MS_PER_SEC);
#endif
    _try_auto_register();
#endif

    while (1) {
        msg_receive(&in);
        if (in.type == UPDATE_TIMEOUT) {
            if (cord_ep_update() == CORD_EP_OK) {
                _set_timer(UPDATE_TIMEOUT, TIMEOUT_MS);
                _notify(CORD_EP_UPDATED);
            }
            else {
                _notify(CORD_EP_DEREGISTERED);
#if IS_ACTIVE(CONFIG_CORD_EP_AUTO_DISCOVER)
                _set_timer(DISCOVER_TIMEOUT, RETRY_MS);
#endif
            }
        }
#if IS_ACTIVE(CONFIG_CORD_EP_AUTO_DISCOVER)
        else if (in.type == DISCOVER_TIMEOUT) {
            _try_auto_register();
        }
#endif
    }

    return NULL;    /* should never be reached */
}

void cord_ep_standalone_run(void)
{
    thread_create(_stack, sizeof(_stack), PRIO, 0,
                  _reg_runner, NULL, TNAME);
}

void cord_ep_standalone_signal(bool connected)
{
    /* clear timer in any case */
    ztimer_remove(ZTIMER_MSEC, &_timer);
    /* reset the update timer in case a connection was established or updated */
    if (connected) {
        _set_timer(UPDATE_TIMEOUT, TIMEOUT_MS);
        _notify(CORD_EP_REGISTERED);
    }
    else {
        _notify(CORD_EP_DEREGISTERED);
    }
}

void cord_ep_standalone_reg_cb(cord_ep_standalone_cb_t cb)
{
    /* Note: we do not allow re-setting the callback (via passing cb := NULL),
     *       as this would mean additional complexity for synchronizing the
     *       value of `_cb` to prevent concurrency issues... */
    assert(cb);
    _cb = cb;
}
