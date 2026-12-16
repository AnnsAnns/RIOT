/*
 * SPDX-FileCopyrightText: 2017 Freie Universität Berlin
 * SPDX-License-Identifier: LGPL-2.1-only
 */

/**
 * @ingroup     net_cord_common
 * @{
 *
 * @file
 * @brief       Implementation of common functions for CoRE RD clients
 *
 * @author      Hauke Petersen <hauke.petersen@fu-berlin.de>
 *
 * @}
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "fmt.h"
#include "luid.h"
#include "modules.h"

#include "net/cord/common.h"

#define ENABLE_DEBUG 0
#include "debug.h"

#ifdef CONFIG_CORD_EP
#define BUFSIZE         (sizeof(CONFIG_CORD_EP))   /* contains \0 termination char */
#else
#define PREFIX_LEN      (sizeof(CORD_EP_PREFIX))        /* contains \0 char */
#define BUFSIZE         (PREFIX_LEN + CORD_EP_SUFFIX_LEN)
#endif

char cord_common_ep[BUFSIZE];

void cord_common_init(void)
{
#ifdef CONFIG_CORD_EP
    memcpy(cord_common_ep, CONFIG_CORD_EP, BUFSIZE);
#else
    uint8_t luid[CORD_EP_SUFFIX_LEN / 2];

    if (PREFIX_LEN > 1) {
        memcpy(cord_common_ep, CORD_EP_PREFIX, (PREFIX_LEN - 1));
    }

    luid_get(luid, sizeof(luid));
    fmt_bytes_hex(&cord_common_ep[PREFIX_LEN - 1], luid, sizeof(luid));
    cord_common_ep[BUFSIZE - 1] = '\0';
#endif
}

#if IS_USED(MODULE_GCOAP)
int cord_common_add_qstring(coap_pkt_t *pkt)
{
    /* extend the url with some query string options */
    int res = coap_opt_add_uri_query(pkt, "ep", cord_common_ep);
    if (res < 0) {
        return res;
    }

    /* [optional] set the lifetime parameter */
#if CONFIG_CORD_LT
    char lt[11];
    lt[fmt_u32_dec(lt, CONFIG_CORD_LT)] = '\0';
    res = coap_opt_add_uri_query(pkt, "lt", lt);
    if (res < 0) {
        return res;
    }
#endif

    /* [optional] set the domain parameter */
#ifdef CORD_D
    res = coap_opt_add_uri_query(pkt, "d", CORD_D);
    if (res < 0) {
        return res;
    }
#endif

#ifdef CONFIG_CORD_EXTRAARGS
    static const char *extra[] = { CONFIG_CORD_EXTRAARGS };
    for (unsigned i = 0; i < ARRAY_SIZE(extra); ++i) {
        res = coap_opt_add_uri_query(pkt, extra[i], NULL);
        if (res < 0) {
            return res;
        }
    }
#endif

    return 0;
}
#endif /* IS_USED(MODULE_GCOAP) */

#if IS_USED(MODULE_UNICOAP)
static int _unicoap_add_kv_query(unicoap_options_t *options,
                                 const char *key, const char *val)
{
    char qbuf[64];
    int n = snprintf(qbuf, sizeof(qbuf), "%s=%s", key, val);

    if ((n < 0) || ((size_t)n >= sizeof(qbuf))) {
        return -ENOBUFS;
    }
    return unicoap_options_add_uri_query(options, qbuf, (size_t)n);
}

int cord_common_add_qstring_unicoap(unicoap_options_t *options)
{
    int res = _unicoap_add_kv_query(options, "ep", cord_common_ep);
    if (res < 0) {
        return res;
    }

#if CONFIG_CORD_LT
    char lt[11];
    lt[fmt_u32_dec(lt, CONFIG_CORD_LT)] = '\0';
    res = _unicoap_add_kv_query(options, "lt", lt);
    if (res < 0) {
        return res;
    }
#endif

#ifdef CORD_D
    res = _unicoap_add_kv_query(options, "d", CORD_D);
    if (res < 0) {
        return res;
    }
#endif

#ifdef CONFIG_CORD_EXTRAARGS
    static const char *extra[] = { CONFIG_CORD_EXTRAARGS };
    for (unsigned i = 0; i < ARRAY_SIZE(extra); ++i) {
        res = unicoap_options_add_uri_query_string(options, extra[i]);
        if (res < 0) {
            return res;
        }
    }
#endif

    return 0;
}
#endif /* IS_USED(MODULE_UNICOAP) */
