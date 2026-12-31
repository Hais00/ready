/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
/* No UAPI pointers on the wire. The local driver reconstructs the
 * variable-length version query in the client's own memory. */
struct rk_version {
    int major, minor, patch;
    unsigned name_len, date_len, desc_len;
    char name[32], date[32], desc[128];
};
