/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TX_METER_CLIENT_H
#define TX_METER_CLIENT_H
#include "include/sbitx_io.h"
#include <stdio.h>
bool tx_meter_client_print(controller_conn *conn, FILE *out);
#endif
