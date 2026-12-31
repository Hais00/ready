/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "Peer.h"

static inline int rk_check(int got, int expected, int line)
{
    if (got == expected) return 0;
    fprintf(stderr, "RK_CHECK line=%d status=%d expected=%d\n", line, got, expected);
    return 1;
}
#define RK_REQUIRE(x, value) do { if (rk_check((x), (value), __LINE__)) return 1; } while (0)
#define RK_OK(x) RK_REQUIRE(x, 0)
#define RK_TRUE(x) RK_REQUIRE(!!(x), 1)
static inline int cmd(RKClient *c, unsigned op, uint64_t id)
{
    return rk_call(c, op, id, 0, 0, NULL);
}

static inline int rk_checks(RKClient *c)
{
    for (unsigned i = 0; i < 6; ++i)
        RK_REQUIRE(rk_bad_request(c, i), i < 4 ? -LKL_EACCES : i == 4 ? -LKL_EINVAL : -LKL_EOPNOTSUPP);
    RK_OK(cmd(c, RK_QUERY_NODE, RENDER));
    RK_REQUIRE(cmd(c, RK_QUERY_NODE, PRIMARY), -LKL_EACCES);
    RK_REQUIRE(cmd(c, RK_QUERY_NODE, NODE_COUNT), -LKL_EINVAL);
    uint64_t stale = 0, live = 0;
    RK_OK(rk_call(c, RK_CREATE, 0, 0, 0, &stale));
    RK_OK(cmd(c, RK_DROP, stale));
    RK_OK(rk_call(c, RK_CREATE, 0, 0, 0, &live));
    RK_TRUE(live && stale && live != stale);
    RK_REQUIRE(cmd(c, RK_DROP, stale), -LKL_EBADF);
    RK_REQUIRE(rk_call(c, RK_READ, live, UINT64_MAX - 7, 16, NULL), -LKL_EINVAL);
    RK_REQUIRE(rk_call(c, RK_WRITE_END, live, RK_LENGTH - 1, 2, NULL), -LKL_EINVAL);
    RK_REQUIRE(rk_call(c, RK_WRITE_END, live, RK_OFFSET, 0, NULL), -LKL_EINVAL);
    RK_REQUIRE(rk_call(c, RK_READ, live, RK_OFFSET, RK_IMAGE, NULL), -LKL_EACCES);
    RK_REQUIRE(cmd(c, RK_OFFER, live), -LKL_EPERM);
    /* Leave this valid object to prove teardown reclaims descriptors. */
    return 0;
}

static inline int rk_exchange_image(RKClient *c, const void *picture)
{
    const unsigned role = c->join.hello.role;
    const bool abandoned = c->join.flags & RK_DROP_TEST;
    uint64_t id = 0;
    if (role != RK_READER) {
        memcpy(c->stage, picture, RK_IMAGE);
        RK_OK(rk_call(c, RK_CREATE, 0, 0, 0, &id));
        RK_OK(cmd(c, RK_WRITE_BEGIN, id));
        RK_REQUIRE(cmd(c, RK_POLL, id), -LKL_ETIMEDOUT);
        if (role == RK_PRODUCER) {
            RK_OK(cmd(c, RK_OFFER, id));
            RK_REQUIRE(cmd(c, RK_OFFER, id), -LKL_EALREADY);
            RK_OK(cmd(c, RK_EVENT, id));
            if (abandoned) _exit(42);
        }
        RK_OK(rk_call(c, RK_WRITE_END, id, RK_OFFSET, RK_IMAGE, NULL));
        RK_OK(cmd(c, RK_POLL, id));
        if (role == RK_PRODUCER) return 0;
    } else {
        uint64_t foreign = 0;
        RK_OK(rk_call(c, RK_OBSERVE, 0, 0, 0, &foreign));
        RK_TRUE(foreign);
        RK_REQUIRE(cmd(c, RK_DROP, foreign), -LKL_EBADF);
        RK_REQUIRE(cmd(c, RK_ACCEPT, foreign ^ UINT64_MAX), -LKL_EACCES);
        RK_OK(rk_call(c, RK_ACCEPT, foreign, 0, 0, &id));
        RK_TRUE(id && id != foreign);
        RK_REQUIRE(cmd(c, RK_ACCEPT, foreign), -LKL_EALREADY);
        RK_REQUIRE(rk_call(c, RK_WRITE_END, id, RK_OFFSET, RK_IMAGE, NULL), -LKL_EACCES);
        RK_REQUIRE(rk_call(c, RK_READ, id, RK_OFFSET, RK_IMAGE, NULL), -LKL_EACCES);
        RK_REQUIRE(cmd(c, RK_POLL, id), -LKL_ETIMEDOUT);
        RK_OK(cmd(c, RK_POST, id));
        RK_REQUIRE(cmd(c, RK_POST, id), -LKL_EPERM);
        RK_REQUIRE(cmd(c, RK_WAIT, id), abandoned ? -LKL_ECANCELED : 0);
        /* Test stronger lifetime than signal: read only after waitpid and
         * complete producer teardown in the kernel owner. */
        RK_OK(cmd(c, RK_TEST_EXITED, 0));
        if (abandoned) {
            RK_REQUIRE(rk_call(c, RK_READ, id, RK_OFFSET, RK_IMAGE, NULL), -LKL_EACCES);
            return 0;
        }
    }
    memset(c->stage, 0, RK_IMAGE);
    RK_OK(rk_call(c, RK_READ, id, RK_OFFSET, RK_IMAGE, NULL));
    RK_OK(cmd(c, RK_DROP, id));
    return 0;
}
