/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "Owner.h"

int rk_driver_call(RKWorker *worker, const Request *op, Reply *out, RKBuffer *allowed);
int rk_driver_close(RKWorker *worker);
