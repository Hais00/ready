/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "shared_checks.h"
int main(void)
{
    RKClient c;
    RK_OK(rk_join(&c));
    RK_OK(rk_checks(&c));
    RK_OK(cmd(&c, RK_TEST_START, 0));
    uint64_t serial = c.sequence;
    unsigned char picture[RK_IMAGE];
    for (size_t j = 0; j < sizeof(picture); ++j) picture[j] = (uint8_t)(3 + j * 17);
    RK_TRUE(c.sequence == serial);
    RK_OK(cmd(&c, RK_TEST_READY, 0));
    RK_OK(rk_exchange_image(&c, picture));
    const bool checked = c.join.hello.role != RK_PRODUCER && !(c.join.flags & RK_DROP_TEST);
    if (checked) RK_TRUE(!memcmp(picture, c.stage, RK_IMAGE));
    RK_OK(cmd(&c, RK_BYE, 0));
    printf("RK_CHECKED role=%u bytes=%u packets=%llu sent=%llu received=%llu\n", c.join.hello.role,
           checked ? RK_IMAGE : 0, c.sequence, c.sent, c.received);
    rk_leave(&c);
    return 0;
}
