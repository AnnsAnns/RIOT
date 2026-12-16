/*
 * SPDX-FileCopyrightText: 2017-2018 Freie Universität Berlin
 * SPDX-License-Identifier: LGPL-2.1-only
 */

/**
 * @ingroup     net_cord_ep
 * @{
 *
 * @file
 * @brief       CoRE Resource Directory endpoint implementation
 *
 * @author      Hauke Petersen <hauke.petersen@fu-berlin.de>
 *
 * @}
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "assert.h"
#include "modules.h"
#include "mutex.h"
#include "random.h"
#include "time_units.h"
#include "ztimer.h"

#include "net/cord/common.h"
#include "net/cord/ep.h"
#include "net/ipv6/addr.h"
#include "net/sock/udp.h"

#if IS_USED(MODULE_UNICOAP)
#include "net/unicoap.h"
#else
#include "thread_flags.h"
#include "net/gcoap.h"
#endif

#if IS_USED(MODULE_CORD_EP_STANDALONE)
#include "net/cord/ep_standalone.h"
#endif

#if IS_USED(MODULE_GNRC_NETIF)
#include "net/gnrc/netif.h"
#endif

#if IS_USED(MODULE_GNRC_IPV6_NIB)
#include "net/gnrc/ipv6/nib/ft.h"
#include "net/gnrc/ipv6/nib/pl.h"
#endif

#define ENABLE_DEBUG        0
#include "debug.h"

#define CORD_COAP_PORT          (5683U)

#if IS_USED(MODULE_GNRC_SOCK_UDP) || IS_USED(MODULE_LWIP_SOCK_UDP)
#define CORD_COAP_FORMAT_LINK   (40U)
#define CORD_COAP_OPT_CF        (12U)
#define MCAST_BUF_SIZE          (256U)
#define MCAST_TIMEOUT_MS        (2000U)
#endif

static char _rd_loc[CONFIG_CORD_URI_MAX];
static char _rd_regif[CONFIG_CORD_URI_MAX];
static sock_udp_ep_t _rd_remote;

static mutex_t _mutex = MUTEX_INIT;

#if IS_USED(MODULE_GNRC_SOCK_UDP) || IS_USED(MODULE_LWIP_SOCK_UDP)
static uint8_t _mcast_buf[MCAST_BUF_SIZE];

/* All CoAP Nodes multicast addresses (RFC 7252 Section 12.8 / RFC 9176 Section 4.1) */
static const ipv6_addr_t _all_coap_link_local = {
    .u8 = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfd }
};
static const ipv6_addr_t _all_coap_site_local = {
    .u8 = { 0xff, 0x05, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfd }
};
#endif

/*
 * Parse a CoRE Link Format payload (RFC 6690) to extract the RD registration
 * interface URI (e.g. "</rd>;rt=\"core.rd\"" -> "/rd").
 * Prefers a link carrying rt="core.rd" or rt=core.rd, falling back to the
 * first <...> link if no explicit rt attribute is present.
 */
static int _parse_regif(const char *payload, size_t payload_len,
                        char *regif, size_t maxlen)
{
    const char *p = payload;
    const char *limit = payload + payload_len;
    const char *fallback_start = NULL;
    size_t fallback_len = 0;

    while (p < limit) {
        while ((p < limit) && (*p != '<')) {
            p++;
        }
        if (p >= limit) {
            break;
        }
        const char *uri_start = ++p;
        while ((p < limit) && (*p != '>')) {
            p++;
        }
        if (p >= limit) {
            break;
        }
        size_t uri_len = (size_t)(p - uri_start);
        p++;

        const char *attr_start = p;
        while ((p < limit) && (*p != ',')) {
            p++;
        }
        size_t attr_len = (size_t)(p - attr_start);

        if ((uri_len > 0) && (uri_len < maxlen)) {
            if (fallback_start == NULL) {
                fallback_start = uri_start;
                fallback_len = uri_len;
            }
            for (size_t i = 0; i + 10 <= attr_len; i++) {
                if (((i + 12 <= attr_len) &&
                     (memcmp(&attr_start[i], "rt=\"core.rd\"", 12) == 0)) ||
                    ((memcmp(&attr_start[i], "rt=core.rd", 10) == 0) &&
                     ((i + 10 == attr_len) || (attr_start[i + 10] == ';')))) {
                    memcpy(regif, uri_start, uri_len);
                    regif[uri_len] = '\0';
                    return CORD_EP_OK;
                }
            }
        }
    }

    if (fallback_start != NULL) {
        memcpy(regif, fallback_start, fallback_len);
        regif[fallback_len] = '\0';
        return CORD_EP_OK;
    }

    return CORD_EP_NORD;
}

#if IS_USED(MODULE_GNRC_NETIF)
static bool _get_valid_global_ipv6(ipv6_addr_t *out)
{
    gnrc_netif_t *netif = NULL;

    while ((netif = gnrc_netif_iter(netif)) != NULL) {
        gnrc_netif_acquire(netif);
        for (unsigned i = 0; i < CONFIG_GNRC_NETIF_IPV6_ADDRS_NUMOF; i++) {
            if ((gnrc_netif_ipv6_addr_get_state(netif, i) ==
                 GNRC_NETIF_IPV6_ADDRS_FLAGS_STATE_VALID) &&
                ipv6_addr_is_global(&netif->ipv6.addrs[i])) {
                if (out != NULL) {
                    *out = netif->ipv6.addrs[i];
                }
                gnrc_netif_release(netif);
                return true;
            }
        }
        gnrc_netif_release(netif);
    }
    return false;
}
#endif

#if IS_USED(MODULE_UNICOAP)
/* =========================================================================
 * unicoap backend
 * ========================================================================= */

#define UNICOAP_OPT_BUF_SIZE        (192U)
#define UNICOAP_PAYLOAD_BUF_SIZE    (256U)
#define UNICOAP_DISCOVER_TIMEOUT_MS (3000U)
#define UNICOAP_REQ_TIMEOUT_MS      (5000U)

static uint8_t _req_opt_buf[UNICOAP_OPT_BUF_SIZE];
static unicoap_options_t _req_options;
static char _payload_buf[UNICOAP_PAYLOAD_BUF_SIZE];

typedef struct {
    char *regif;
    size_t maxlen;
} _discover_ctx_t;

static unicoap_endpoint_t _udp_to_unicoap_ep(const sock_udp_ep_t *remote)
{
    unicoap_endpoint_t ep;

    memset(&ep, 0, sizeof(ep));
    ep.proto = UNICOAP_PROTO_UDP;
    ep.udp_ep = *remote;
    return ep;
}

static int _add_uri_path(unicoap_options_t *options, const char *path)
{
    if ((path == NULL) || (path[0] == '\0')) {
        return 0;
    }

    const char *p = path;
    if (*p == '/') {
        p++;
    }
    if (*p == '\0') {
        return 0;
    }

    while (1) {
        const char *slash = strchr(p, '/');
        if (slash != NULL) {
            if (unicoap_options_add_uri_path_component(
                    options, p, (size_t)(slash - p)) < 0) {
                return -1;
            }
            p = slash + 1;
        }
        else {
            /* Preserve trailing empty segment (e.g. "/resourcedirectory/") */
            if (unicoap_options_add_uri_path_component(options, p,
                                                       strlen(p)) < 0) {
                return -1;
            }
            break;
        }
    }
    return 0;
}

static ssize_t _copy_location_path(const unicoap_options_t *options,
                                   char *buf, size_t cap)
{
    unicoap_options_iterator_t it;
    unicoap_options_iterator_init(&it, (unicoap_options_t *)options);

    size_t pos = 0;
    const uint8_t *comp = NULL;
    ssize_t len;

    while ((len = unicoap_options_get_next_by_number(
                &it, UNICOAP_OPTION_LOCATION_PATH, &comp)) >= 0) {
        if (pos + 1 + (size_t)len + 1 > cap) {
            return -ENOBUFS;
        }
        buf[pos++] = '/';
        if (len > 0) {
            memcpy(&buf[pos], comp, (size_t)len);
            pos += (size_t)len;
        }
    }
    buf[pos] = '\0';
    return (ssize_t)pos;
}

static int _on_discover_resp(const unicoap_message_t *response,
                             const unicoap_aux_t *aux, int error, void *arg)
{
    (void)aux;
    _discover_ctx_t *ctx = arg;

    if (error < 0) {
        return (error == -ETIMEDOUT) ? CORD_EP_TIMEOUT : CORD_EP_ERR;
    }
    if (unicoap_response_get_status(response) != UNICOAP_STATUS_CONTENT) {
        return CORD_EP_NORD;
    }

    unicoap_content_format_t cf;
    if ((response->options != NULL) &&
        (unicoap_options_get_content_format(response->options, &cf) >= 0) &&
        (cf != UNICOAP_FORMAT_LINK)) {
        return CORD_EP_NORD;
    }
    if ((response->payload == NULL) || (response->payload_size == 0)) {
        return CORD_EP_NORD;
    }

    return _parse_regif((const char *)response->payload, response->payload_size,
                        ctx->regif, ctx->maxlen);
}

static int _on_register_resp(const unicoap_message_t *response,
                             const unicoap_aux_t *aux, int error, void *arg)
{
    (void)arg;

    if (error < 0) {
        DEBUG("cord_ep: register error %d\n", error);
        return (error == -ETIMEDOUT) ? CORD_EP_TIMEOUT : CORD_EP_ERR;
    }
    if (unicoap_response_get_status(response) != UNICOAP_STATUS_CREATED) {
        DEBUG("cord_ep: register rejected: %s\n",
              unicoap_string_from_status(unicoap_response_get_status(response)));
        return CORD_EP_ERR;
    }
    if (response->options == NULL) {
        return CORD_EP_ERR;
    }

    ssize_t len = _copy_location_path(response->options, _rd_loc,
                                      sizeof(_rd_loc));
    if (len <= 0) {
        _rd_loc[0] = '\0';
        return (len == -ENOBUFS) ? CORD_EP_OVERFLOW : CORD_EP_ERR;
    }

    if ((aux != NULL) && (aux->remote != NULL)) {
        _rd_remote = aux->remote->udp_ep;
    }
    return CORD_EP_OK;
}

static int _on_update_resp(const unicoap_message_t *response,
                           const unicoap_aux_t *aux, int error, void *arg)
{
    (void)aux;
    (void)arg;

    if (error < 0) {
        return (error == -ETIMEDOUT) ? CORD_EP_TIMEOUT : CORD_EP_ERR;
    }
    return (unicoap_response_get_status(response) == UNICOAP_STATUS_CHANGED)
           ? CORD_EP_OK : CORD_EP_ERR;
}

static int _on_remove_resp(const unicoap_message_t *response,
                           const unicoap_aux_t *aux, int error, void *arg)
{
    (void)aux;
    (void)arg;

    if (error < 0) {
        return (error == -ETIMEDOUT) ? CORD_EP_TIMEOUT : CORD_EP_ERR;
    }
    return (unicoap_response_get_status(response) == UNICOAP_STATUS_DELETED)
           ? CORD_EP_OK : CORD_EP_ERR;
}

static int _discover_internal(const sock_udp_ep_t *remote,
                              char *regif, size_t maxlen)
{
    unicoap_options_init(&_req_options, _req_opt_buf, sizeof(_req_opt_buf));
    if ((_add_uri_path(&_req_options, "/.well-known/core") < 0) ||
        (unicoap_options_add_uri_query_string(&_req_options, "rt=core.rd") < 0)) {
        return CORD_EP_ERR;
    }

    unicoap_message_t req;
    unicoap_request_init(&req, UNICOAP_METHOD_GET, NULL, 0);
    req.options = &_req_options;

    unicoap_endpoint_t ep = _udp_to_unicoap_ep(remote);
    unicoap_destination_t dst = unicoap_destination_endpoint(&ep);
    _discover_ctx_t ctx = { .regif = regif, .maxlen = maxlen };
    unicoap_request_parameters_t params = {
        .callback_arg = &ctx,
        .timeout_ms = UNICOAP_DISCOVER_TIMEOUT_MS,
    };

    int res = unicoap_send_request_sync(&req, &dst, _on_discover_resp, &params,
                                        UNICOAP_REQUEST_FLAG_RELIABLE);
    return (res <= 0 && res >= CORD_EP_OVERFLOW) ? res : CORD_EP_ERR;
}

static int _register_send(const sock_udp_ep_t *remote)
{
    unicoap_options_init(&_req_options, _req_opt_buf, sizeof(_req_opt_buf));
    if ((_add_uri_path(&_req_options, _rd_regif) < 0) ||
        (unicoap_options_set_content_format(&_req_options,
                                            UNICOAP_FORMAT_LINK) < 0) ||
        (cord_common_add_qstring_unicoap(&_req_options) < 0)) {
        return CORD_EP_ERR;
    }

#if IS_USED(MODULE_GNRC_NETIF)
    /*
     * If registering via a link-local RD address while we hold a valid global
     * IPv6 address, advertise our global base URI (RFC 9176 Section 5.1).
     */
    ipv6_addr_t global_addr;
    if (ipv6_addr_is_link_local((const ipv6_addr_t *)remote->addr.ipv6) &&
        _get_valid_global_ipv6(&global_addr)) {
        char addr_str[IPV6_ADDR_MAX_STR_LEN];
        char qbuf[64];
        ipv6_addr_to_str(addr_str, &global_addr, sizeof(addr_str));
        snprintf(qbuf, sizeof(qbuf), "base=coap://[%s]", addr_str);
        if (unicoap_options_add_uri_query_string(&_req_options, qbuf) < 0) {
            return CORD_EP_ERR;
        }
    }
#endif

    ssize_t link_len = unicoap_resource_core_link_format_build(
        _payload_buf, sizeof(_payload_buf), UNICOAP_PROTO_UDP);
    if (link_len < 0) {
        return CORD_EP_ERR;
    }

    unicoap_message_t req;
    unicoap_request_init(&req, UNICOAP_METHOD_POST,
                         (uint8_t *)_payload_buf, (size_t)link_len);
    req.options = &_req_options;

    unicoap_endpoint_t ep = _udp_to_unicoap_ep(remote);
    unicoap_destination_t dst = unicoap_destination_endpoint(&ep);
    unicoap_request_parameters_t params = { .timeout_ms = UNICOAP_REQ_TIMEOUT_MS };

    _rd_remote = *remote;
    int res = unicoap_send_request_sync(&req, &dst, _on_register_resp, &params,
                                        UNICOAP_REQUEST_FLAG_RELIABLE);
    return (res <= 0 && res >= CORD_EP_OVERFLOW) ? res : CORD_EP_ERR;
}

static int _update_remove(unicoap_method_t method,
                          unicoap_response_callback_t cb)
{
    if (_rd_loc[0] == '\0') {
        return CORD_EP_NORD;
    }

    unicoap_options_init(&_req_options, _req_opt_buf, sizeof(_req_opt_buf));
    if (_add_uri_path(&_req_options, _rd_loc) < 0) {
        return CORD_EP_ERR;
    }

    unicoap_message_t req;
    unicoap_request_init(&req, method, NULL, 0);
    req.options = &_req_options;

    unicoap_endpoint_t ep = _udp_to_unicoap_ep(&_rd_remote);
    unicoap_destination_t dst = unicoap_destination_endpoint(&ep);
    unicoap_request_parameters_t params = { .timeout_ms = UNICOAP_REQ_TIMEOUT_MS };

    int res = unicoap_send_request_sync(&req, &dst, cb, &params,
                                        UNICOAP_REQUEST_FLAG_RELIABLE);
    return (res <= 0 && res >= CORD_EP_OVERFLOW) ? res : CORD_EP_ERR;
}

static int _update_internal(void)
{
    return _update_remove(UNICOAP_METHOD_POST, _on_update_resp);
}

static int _remove_internal(void)
{
    return _update_remove(UNICOAP_METHOD_DELETE, _on_remove_resp);
}

#else /* IS_USED(MODULE_GCOAP) */
/* =========================================================================
 * gcoap backend
 * ========================================================================= */

#define FLAG_SUCCESS        (0x0001)
#define FLAG_TIMEOUT        (0x0002)
#define FLAG_ERR            (0x0004)
#define FLAG_OVERFLOW       (0x0008)
#define FLAG_NORD           (0x0010)
#define FLAG_MASK           (0x001f)

#define BUFSIZE             (512U)

static char *_regif_buf;
static size_t _regif_buf_len;
static thread_t *_waiter;
static uint8_t buf[BUFSIZE];

static int _sync(void)
{
    thread_flags_t flags = thread_flags_wait_any(FLAG_MASK);

    if (flags & FLAG_ERR) {
        return CORD_EP_ERR;
    }
    else if (flags & FLAG_TIMEOUT) {
        return CORD_EP_TIMEOUT;
    }
    else if (flags & FLAG_OVERFLOW) {
        return CORD_EP_OVERFLOW;
    }
    else if (flags & FLAG_NORD) {
        return CORD_EP_NORD;
    }
    else {
        return CORD_EP_OK;
    }
}

static void _on_register(const gcoap_request_memo_t *memo, coap_pkt_t *pdu,
                         const sock_udp_ep_t *remote)
{
    thread_flags_t flag = FLAG_ERR;

    if ((memo->state == GCOAP_MEMO_RESP) &&
        (coap_get_code_raw(pdu) == COAP_CODE_CREATED)) {
        /* read the location header and save the RD details on success */
        if (coap_get_location_path(pdu, _rd_loc, sizeof(_rd_loc)) > 0) {
            memcpy(&_rd_remote, remote, sizeof(_rd_remote));
            flag = FLAG_SUCCESS;
        }
        else {
            flag = FLAG_OVERFLOW;
        }
    }
    else if (memo->state == GCOAP_MEMO_TIMEOUT) {
        flag = FLAG_TIMEOUT;
    }

    thread_flags_set(_waiter, flag);
}

static void _on_update_remove(unsigned req_state, coap_pkt_t *pdu, uint8_t code)
{
    thread_flags_t flag = FLAG_ERR;

    if ((req_state == GCOAP_MEMO_RESP) && (coap_get_code_raw(pdu) == code)) {
        flag = FLAG_SUCCESS;
    }
    else if (req_state == GCOAP_MEMO_TIMEOUT) {
        flag = FLAG_TIMEOUT;
    }

    thread_flags_set(_waiter, flag);
}

static void _on_update(const gcoap_request_memo_t *memo, coap_pkt_t *pdu,
                       const sock_udp_ep_t *remote)
{
    (void)remote;
    _on_update_remove(memo->state, pdu, COAP_CODE_CHANGED);
}

static void _on_remove(const gcoap_request_memo_t *memo, coap_pkt_t *pdu,
                       const sock_udp_ep_t *remote)
{
    (void)remote;
    _on_update_remove(memo->state, pdu, COAP_CODE_DELETED);
}

static void _on_discover(const gcoap_request_memo_t *memo, coap_pkt_t *pdu,
                         const sock_udp_ep_t *remote)
{
    thread_flags_t flag = FLAG_NORD;
    (void)remote;

    if (memo->state == GCOAP_MEMO_RESP) {
        unsigned ct = coap_get_content_type(pdu);
        if ((ct == COAP_FORMAT_LINK) && (pdu->payload_len > 0) &&
            (_parse_regif((const char *)pdu->payload, pdu->payload_len,
                          _regif_buf, _regif_buf_len) == CORD_EP_OK)) {
            flag = FLAG_SUCCESS;
        }
    }
    else if (memo->state == GCOAP_MEMO_TIMEOUT) {
        flag = FLAG_TIMEOUT;
    }

    thread_flags_set(_waiter, flag);
}

static int _discover_internal(const sock_udp_ep_t *remote,
                              char *regif, size_t maxlen)
{
    coap_pkt_t pkt;

    _waiter = thread_get_active();
    _regif_buf = regif;
    _regif_buf_len = maxlen;

    int res = gcoap_req_init(&pkt, buf, sizeof(buf), COAP_METHOD_GET,
                             "/.well-known/core");
    if (res < 0) {
        return CORD_EP_ERR;
    }
    coap_pkt_set_type(&pkt, COAP_TYPE_CON);
    coap_opt_add_uri_query(&pkt, "rt", "core.rd");
    size_t pkt_len = coap_opt_finish(&pkt, COAP_OPT_FINISH_NONE);
    res = gcoap_req_send(buf, pkt_len, remote, NULL, _on_discover, NULL,
                         GCOAP_SOCKET_TYPE_UNDEF);
    if (res <= 0) {
        return CORD_EP_ERR;
    }
    return _sync();
}

static int _register_send(const sock_udp_ep_t *remote)
{
    coap_pkt_t pkt;

    _waiter = thread_get_active();
    int res = gcoap_req_init(&pkt, buf, sizeof(buf), COAP_METHOD_POST,
                             _rd_regif);
    if (res < 0) {
        return CORD_EP_ERR;
    }
    coap_pkt_set_type(&pkt, COAP_TYPE_CON);
    coap_opt_add_uint(&pkt, COAP_OPT_CONTENT_FORMAT, COAP_FORMAT_LINK);
    res = cord_common_add_qstring(&pkt);
    if (res < 0) {
        return CORD_EP_ERR;
    }

    ssize_t pkt_len = coap_opt_finish(&pkt, COAP_OPT_FINISH_PAYLOAD);
    res = gcoap_get_resource_list(pkt.payload, pkt.payload_len,
                                  COAP_FORMAT_LINK, GCOAP_SOCKET_TYPE_UNDEF);
    if (res < 0) {
        return CORD_EP_ERR;
    }
    pkt_len += res;

    res = gcoap_req_send(buf, pkt_len, remote, NULL, _on_register, NULL,
                         GCOAP_SOCKET_TYPE_UNDEF);
    if (res <= 0) {
        return CORD_EP_ERR;
    }
    return _sync();
}

static int _update_remove(unsigned code, gcoap_resp_handler_t handle)
{
    coap_pkt_t pkt;

    if (_rd_loc[0] == '\0') {
        return CORD_EP_NORD;
    }

    _waiter = thread_get_active();
    int res = gcoap_req_init(&pkt, buf, sizeof(buf), code, _rd_loc);
    if (res < 0) {
        return CORD_EP_ERR;
    }
    coap_pkt_set_type(&pkt, COAP_TYPE_CON);
    ssize_t pkt_len = coap_opt_finish(&pkt, COAP_OPT_FINISH_NONE);

    ssize_t send_len = gcoap_req_send(buf, pkt_len, &_rd_remote, NULL,
                                      handle, NULL, GCOAP_SOCKET_TYPE_UNDEF);
    if (send_len <= 0) {
        return CORD_EP_ERR;
    }
    return _sync();
}

static int _update_internal(void)
{
    return _update_remove(COAP_METHOD_POST, _on_update);
}

static int _remove_internal(void)
{
    return _update_remove(COAP_METHOD_DELETE, _on_remove);
}
#endif /* IS_USED(MODULE_UNICOAP) */

/* =========================================================================
 * Automatic RD discovery (backend-independent, RFC 9176 Section 4.1)
 * ========================================================================= */

#if IS_USED(MODULE_GNRC_SOCK_UDP) || IS_USED(MODULE_LWIP_SOCK_UDP)
static int _parse_mcast_coap_resp(const uint8_t *data, size_t len,
                                  const uint8_t token[4],
                                  char *regif, size_t maxlen)
{
    if (len < 8) {
        return CORD_EP_ERR;
    }
    uint8_t ver = (data[0] >> 6) & 0x03;
    uint8_t tkl = data[0] & 0x0f;
    uint8_t code = data[1];

    /* Expect CoAP v1, 4-byte token, 2.05 Content (0x45) */
    if ((ver != 1) || (tkl != 4) || (code != 0x45) ||
        (memcmp(&data[4], token, 4) != 0)) {
        return CORD_EP_ERR;
    }

    size_t pos = 4 + tkl;
    uint16_t opt_num = 0;
    bool has_cf = false;
    uint16_t cf = 0;

    while (pos < len) {
        if (data[pos] == 0xff) {
            pos++;
            break;
        }
        uint16_t delta = (data[pos] >> 4) & 0x0f;
        uint16_t opt_len = data[pos] & 0x0f;
        pos++;

        if (delta == 13) {
            if (pos >= len) {
                return CORD_EP_ERR;
            }
            delta = data[pos++] + 13;
        }
        else if (delta == 14) {
            if (pos + 2 > len) {
                return CORD_EP_ERR;
            }
            delta = (uint16_t)(((uint16_t)data[pos] << 8) | data[pos + 1]) + 269;
            pos += 2;
        }
        else if (delta == 15) {
            return CORD_EP_ERR;
        }

        if (opt_len == 13) {
            if (pos >= len) {
                return CORD_EP_ERR;
            }
            opt_len = data[pos++] + 13;
        }
        else if (opt_len == 14) {
            if (pos + 2 > len) {
                return CORD_EP_ERR;
            }
            opt_len = (uint16_t)(((uint16_t)data[pos] << 8) | data[pos + 1]) + 269;
            pos += 2;
        }
        else if (opt_len == 15) {
            return CORD_EP_ERR;
        }

        if (pos + opt_len > len) {
            return CORD_EP_ERR;
        }
        opt_num += delta;

        if ((opt_num == CORD_COAP_OPT_CF) && (opt_len <= 2)) {
            cf = 0;
            for (uint16_t i = 0; i < opt_len; i++) {
                cf = (uint16_t)((cf << 8) | data[pos + i]);
            }
            has_cf = true;
        }
        pos += opt_len;
    }

    if ((pos >= len) || (has_cf && (cf != CORD_COAP_FORMAT_LINK))) {
        return CORD_EP_NORD;
    }

    return _parse_regif((const char *)&data[pos], len - pos, regif, maxlen);
}

static int _discover_multicast_group(const ipv6_addr_t *group,
                                     uint16_t netif_id,
                                     sock_udp_ep_t *remote_out,
                                     char *regif, size_t maxlen)
{
    sock_udp_t sock;
    sock_udp_ep_t local = {
        .family = AF_INET6,
        .netif = SOCK_ADDR_ANY_NETIF,
        .port = 0,
    };

    if (sock_udp_create(&sock, &local, NULL, 0) < 0) {
        return CORD_EP_ERR;
    }

    /* RFC 7252 NON GET /.well-known/core?rt=core.rd */
    uint32_t mid = random_uint32();
    uint32_t tok_val = random_uint32();
    uint8_t token[4];
    memcpy(token, &tok_val, sizeof(token));

    uint8_t req[36] = {
        0x54, 0x01,
        (uint8_t)(mid >> 8), (uint8_t)(mid & 0xff),
        token[0], token[1], token[2], token[3],
        0xbb, '.', 'w', 'e', 'l', 'l', '-', 'k', 'n', 'o', 'w', 'n',
        0x04, 'c', 'o', 'r', 'e',
        0x4a, 'r', 't', '=', 'c', 'o', 'r', 'e', '.', 'r', 'd',
    };

    sock_udp_ep_t mcast = {
        .family = AF_INET6,
        .netif = netif_id,
        .port = CORD_COAP_PORT,
    };
    memcpy(mcast.addr.ipv6, group->u8, sizeof(mcast.addr.ipv6));

    int res = CORD_EP_TIMEOUT;
    if (sock_udp_send(&sock, req, sizeof(req), &mcast) < 0) {
        res = CORD_EP_ERR;
        goto out;
    }

    uint32_t deadline = ztimer_now(ZTIMER_MSEC) + MCAST_TIMEOUT_MS;
    while (1) {
        uint32_t now = ztimer_now(ZTIMER_MSEC);
        if ((int32_t)(deadline - now) <= 0) {
            break;
        }
        uint32_t remaining_us = (deadline - now) * US_PER_MS;
        sock_udp_ep_t responder = { 0 };

        ssize_t n = sock_udp_recv(&sock, _mcast_buf, sizeof(_mcast_buf),
                                  remaining_us, &responder);
        if (n <= 0) {
            break;
        }

        if (_parse_mcast_coap_resp(_mcast_buf, (size_t)n, token,
                                   regif, maxlen) == CORD_EP_OK) {
#if IS_USED(MODULE_GNRC_NETIF)
            if ((responder.netif == SOCK_ADDR_ANY_NETIF) &&
                (gnrc_netif_numof() == 1)) {
                responder.netif = (uint16_t)gnrc_netif_iter(NULL)->pid;
            }
#endif
            *remote_out = responder;
            res = CORD_EP_OK;
            break;
        }
    }

out:
    sock_udp_close(&sock);
    return res;
}
#endif /* IS_USED(MODULE_GNRC_SOCK_UDP) || IS_USED(MODULE_LWIP_SOCK_UDP) */

#if IS_USED(MODULE_GNRC_IPV6_NIB)
static int _discover_prefix_router(sock_udp_ep_t *remote_out,
                                   char *regif, size_t maxlen)
{
    void *state = NULL;
    gnrc_ipv6_nib_pl_t ple;

    while (gnrc_ipv6_nib_pl_iter(0, &state, &ple)) {
        if ((ple.pfx_len == 0) || (ple.pfx_len >= 128) ||
            !ipv6_addr_is_global(&ple.pfx)) {
            continue;
        }

        /* Derive <advertised-prefix>::1 from the RA prefix list */
        ipv6_addr_t addr = IPV6_ADDR_UNSPECIFIED;
        ipv6_addr_init_prefix(&addr, &ple.pfx, ple.pfx_len);
        addr.u8[15] = 1;

        sock_udp_ep_t candidate = {
            .family = AF_INET6,
            .netif = ple.iface,
            .port = CORD_COAP_PORT,
        };
        memcpy(candidate.addr.ipv6, addr.u8, sizeof(candidate.addr.ipv6));

        if (_discover_internal(&candidate, regif, maxlen) == CORD_EP_OK) {
            *remote_out = candidate;
            return CORD_EP_OK;
        }
    }
    return CORD_EP_NORD;
}

static int _discover_default_router(sock_udp_ep_t *remote_out,
                                    char *regif, size_t maxlen)
{
    void *state = NULL;
    gnrc_ipv6_nib_ft_t fte;

    while (gnrc_ipv6_nib_ft_iter(NULL, 0, &state, &fte)) {
        if ((fte.dst_len != 0) || ipv6_addr_is_unspecified(&fte.next_hop)) {
            continue;
        }

        sock_udp_ep_t router = {
            .family = AF_INET6,
            .netif = fte.iface,
            .port = CORD_COAP_PORT,
        };
        memcpy(router.addr.ipv6, fte.next_hop.u8, sizeof(router.addr.ipv6));

        if (_discover_internal(&router, regif, maxlen) == CORD_EP_OK) {
            *remote_out = router;
            return CORD_EP_OK;
        }
    }
    return CORD_EP_NORD;
}
#endif /* IS_USED(MODULE_GNRC_IPV6_NIB) */

static int _discover_rd_internal(sock_udp_ep_t *remote_out,
                                 char *regif, size_t maxlen)
{
#if IS_USED(MODULE_GNRC_SOCK_UDP) || IS_USED(MODULE_LWIP_SOCK_UDP)
    uint16_t iface_id = SOCK_ADDR_ANY_NETIF;

#if IS_USED(MODULE_GNRC_NETIF)
    gnrc_netif_t *netif = gnrc_netif_iter(NULL);
    if (netif != NULL) {
        iface_id = (uint16_t)netif->pid;
    }

    /* 1. Site-local multicast (ff05::fd) first when a global address exists */
    if (_get_valid_global_ipv6(NULL) &&
        (_discover_multicast_group(&_all_coap_site_local, iface_id,
                                   remote_out, regif, maxlen) == CORD_EP_OK)) {
        return CORD_EP_OK;
    }

    /* 2. Link-local multicast (ff02::fd) on each interface */
    netif = NULL;
    while ((netif = gnrc_netif_iter(netif)) != NULL) {
        if (_discover_multicast_group(&_all_coap_link_local,
                                      (uint16_t)netif->pid,
                                      remote_out, regif, maxlen) == CORD_EP_OK) {
#if IS_USED(MODULE_GNRC_IPV6_NIB)
            if (ipv6_addr_is_link_local((const ipv6_addr_t *)remote_out->addr.ipv6) &&
                _get_valid_global_ipv6(NULL)) {
                sock_udp_ep_t global_rd;
                char global_regif[CONFIG_CORD_URI_MAX];
                if (_discover_prefix_router(&global_rd, global_regif,
                                            sizeof(global_regif)) == CORD_EP_OK) {
                    *remote_out = global_rd;
                    size_t len = strlen(global_regif);
                    if (len < maxlen) {
                        memcpy(regif, global_regif, len + 1);
                    }
                }
            }
#endif
            return CORD_EP_OK;
        }
    }
#else
    if (_discover_multicast_group(&_all_coap_site_local, iface_id,
                                  remote_out, regif, maxlen) == CORD_EP_OK) {
        return CORD_EP_OK;
    }
    if (_discover_multicast_group(&_all_coap_link_local, iface_id,
                                  remote_out, regif, maxlen) == CORD_EP_OK) {
        return CORD_EP_OK;
    }
#endif
#endif /* IS_USED(MODULE_GNRC_SOCK_UDP) || IS_USED(MODULE_LWIP_SOCK_UDP) */

#if IS_USED(MODULE_GNRC_IPV6_NIB)
    /* 3. Fallback: probe border router from RA prefix list, then default router */
#if IS_USED(MODULE_GNRC_NETIF)
    if (_get_valid_global_ipv6(NULL) &&
        (_discover_prefix_router(remote_out, regif, maxlen) == CORD_EP_OK)) {
        return CORD_EP_OK;
    }
#endif
    return _discover_default_router(remote_out, regif, maxlen);
#else
    (void)remote_out;
    (void)regif;
    (void)maxlen;
    return CORD_EP_NORD;
#endif
}

/* =========================================================================
 * Public API
 * ========================================================================= */

int cord_ep_discover_regif(const sock_udp_ep_t *remote,
                           char *regif, size_t maxlen)
{
    assert(remote && regif);

    mutex_lock(&_mutex);
    int res = _discover_internal(remote, regif, maxlen);
    mutex_unlock(&_mutex);
    return res;
}

int cord_ep_discover_rd(sock_udp_ep_t *remote, char *regif, size_t maxlen)
{
    assert(remote && regif);

    mutex_lock(&_mutex);
    int res = _discover_rd_internal(remote, regif, maxlen);
    mutex_unlock(&_mutex);
    return res;
}

int cord_ep_register(const sock_udp_ep_t *remote, const char *regif)
{
    assert(remote);

    int retval;

    mutex_lock(&_mutex);

    /* if no registration interface is given, trigger URI discovery first */
    if ((regif == NULL) || (regif[0] == '\0')) {
        retval = _discover_internal(remote, _rd_regif, sizeof(_rd_regif));
        if (retval != CORD_EP_OK) {
            goto end;
        }
    }
    else {
        size_t regif_len = strlen(regif);
        if (regif_len >= sizeof(_rd_regif)) {
            retval = CORD_EP_OVERFLOW;
            goto end;
        }
        memcpy(_rd_regif, regif, regif_len + 1);
    }

    retval = _register_send(remote);

end:
    if (retval != CORD_EP_OK) {
        _rd_loc[0] = '\0';
    }
#if IS_USED(MODULE_CORD_EP_STANDALONE)
    else {
        cord_ep_standalone_signal(true);
    }
#endif

    mutex_unlock(&_mutex);
    return retval;
}

int cord_ep_update(void)
{
    mutex_lock(&_mutex);
    int res = _update_internal();
    if (res != CORD_EP_OK) {
        /* in case we are not able to reach the RD, we drop the association */
#if IS_USED(MODULE_CORD_EP_STANDALONE)
        cord_ep_standalone_signal(false);
#endif
        _rd_loc[0] = '\0';
    }
    mutex_unlock(&_mutex);
    return res;
}

int cord_ep_remove(void)
{
    mutex_lock(&_mutex);
    if (_rd_loc[0] == '\0') {
        mutex_unlock(&_mutex);
        return CORD_EP_NORD;
    }
#if IS_USED(MODULE_CORD_EP_STANDALONE)
    cord_ep_standalone_signal(false);
#endif
    _remove_internal();
    /* drop the local RD entry in any case */
    _rd_loc[0] = '\0';
    mutex_unlock(&_mutex);
    return CORD_EP_OK;
}

void cord_ep_dump_status(void)
{
    puts("CoAP RD connection status:");

    if (_rd_loc[0] == '\0') {
        puts("  --- not registered with any RD ---");
    }
    else {
        char addr[IPV6_ADDR_MAX_STR_LEN];
        ipv6_addr_to_str(addr, (ipv6_addr_t *)&_rd_remote.addr, sizeof(addr));

        printf("RD address: coap://[%s]:%i\n", addr, (int)_rd_remote.port);
        printf("   ep name: %s\n", cord_common_get_ep());
        printf("  lifetime: %is\n", (int)CONFIG_CORD_LT);
        printf("    reg if: %s\n", _rd_regif);
        printf("  location: %s\n", _rd_loc);
    }
}
