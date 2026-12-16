/*
 * SPDX-FileCopyrightText: 2017-2019 Freie Universität Berlin
 * SPDX-License-Identifier: LGPL-2.1-only
 */

/**
 * @ingroup     net_cord_epsim
 * @{
 *
 * @file
 * @brief       CoRE RD simple registration endpoint implementation
 *
 * @author      Hauke Petersen <hauke.petersen@fu-berlin.de>
 *
 * @}
 */

#include <string.h>

#include "assert.h"
#include "modules.h"
#include "net/cord/common.h"
#include "net/cord/epsim.h"

#if IS_USED(MODULE_UNICOAP)
#include "net/unicoap.h"
#else
#include "net/gcoap.h"
#endif

/* keep state of the latest registration attempt */
static int _state = CORD_EPSIM_ERROR;

#if IS_USED(MODULE_UNICOAP)

#define OPT_BUFSIZE         (128U)

static uint8_t _opt_buf[OPT_BUFSIZE];
static unicoap_options_t _options;

static int _req_handler(const unicoap_message_t *response,
                        const unicoap_aux_t *aux, int error, void *arg)
{
    (void)response;
    (void)aux;
    (void)arg;
    _state = (error == 0) ? CORD_EPSIM_OK : CORD_EPSIM_ERROR;
    return 0;
}

int cord_epsim_register(const sock_udp_ep_t *rd_ep)
{
    assert(rd_ep);

    if (_state == CORD_EPSIM_BUSY) {
        return CORD_EPSIM_BUSY;
    }

    unicoap_options_init(&_options, _opt_buf, sizeof(_opt_buf));
    if ((unicoap_options_add_uri_path_string(&_options, "/.well-known/rd") < 0) ||
        (cord_common_add_qstring_unicoap(&_options) < 0)) {
        return CORD_EPSIM_ERROR;
    }

    unicoap_message_t req;
    unicoap_request_init(&req, UNICOAP_METHOD_POST, NULL, 0);
    req.options = &_options;

    unicoap_endpoint_t ep;
    memset(&ep, 0, sizeof(ep));
    ep.proto = UNICOAP_PROTO_UDP;
    ep.udp_ep = *rd_ep;

    unicoap_destination_t dst = unicoap_destination_endpoint(&ep);
    _state = CORD_EPSIM_BUSY;
    if (unicoap_send_request_async(&req, &dst, _req_handler, NULL,
                                   UNICOAP_REQUEST_FLAG_RELIABLE) < 0) {
        _state = CORD_EPSIM_ERROR;
        return CORD_EPSIM_ERROR;
    }

    return CORD_EPSIM_OK;
}

#else /* IS_USED(MODULE_GCOAP) */

#define BUFSIZE             (128U)

/* we don't want to allocate the CoAP packet and scratch buffer on the stack,
 * as they are too large for that. */
static coap_pkt_t pkt;
static uint8_t buf[BUFSIZE];

static void _req_handler(const gcoap_request_memo_t *memo, coap_pkt_t *pdu,
                         const sock_udp_ep_t *remote)
{
    (void)remote;
    (void)pdu;
    _state = (memo->state == GCOAP_MEMO_RESP) ? CORD_EPSIM_OK : CORD_EPSIM_ERROR;
}

int cord_epsim_register(const sock_udp_ep_t *rd_ep)
{
    assert(rd_ep);

    if (_state == CORD_EPSIM_BUSY) {
        return CORD_EPSIM_BUSY;
    }

    /* build the initial CON packet */
    if (gcoap_req_init(&pkt, buf, sizeof(buf), COAP_METHOD_POST,
                       "/.well-known/rd") < 0) {
        return CORD_EPSIM_ERROR;
    }
    /* make packet confirmable */
    coap_pkt_set_type(&pkt, COAP_TYPE_CON);
    /* add Uri-Query options */
    if (cord_common_add_qstring(&pkt) < 0) {
        return CORD_EPSIM_ERROR;
    }
    /* finish, we don't have any payload */
    ssize_t len = coap_opt_finish(&pkt, COAP_OPT_FINISH_NONE);
    _state = CORD_EPSIM_BUSY;
    if (gcoap_req_send(buf, len, rd_ep, NULL, _req_handler, NULL,
                       GCOAP_SOCKET_TYPE_UNDEF) == 0) {
        return CORD_EPSIM_ERROR;
    }

    return CORD_EPSIM_OK;
}
#endif /* IS_USED(MODULE_UNICOAP) */

int cord_epsim_state(void)
{
    return _state;
}
