/* -*- Mode: C; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * This file is PRIVATE to SSL.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef __tls13hashstate_h_
#define __tls13hashstate_h_

#include "ssl.h"
#include "sslt.h"
#include "sslimpl.h"

/* Enough for a CookieInner and for the self-encrypted form of one. The
 * dominant term is the serialized ECH HPKE context, which carries enc: 32
 * bytes for X25519 but 1120 for MLKEM768-X25519. An application token shares
 * this space, so a very large one can still be rejected; that was true before
 * these larger KEMs as well. */
#define TLS13_MAX_HRR_COOKIE_LEN 2048

SECStatus tls13_MakeHrrCookie(sslSocket *ss, const sslNamedGroupDef *selectedGroup,
                              const PRUint8 *appToken, unsigned int appTokenLen,
                              PRUint8 *buf, unsigned int *len, unsigned int maxlen);
SECStatus tls13_GetHrrCookieLength(sslSocket *ss, unsigned int *length);
SECStatus tls13_HandleHrrCookie(sslSocket *ss,
                                unsigned char *cookie, unsigned int cookieLen,
                                ssl3CipherSuite *previousCipherSuite,
                                const sslNamedGroupDef **previousGroup,
                                PRBool *previousOfferedEch,
                                sslEchCookieData *echData,
                                PRBool recoverState);
#endif
