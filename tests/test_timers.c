#include "cHTTPX_timer.h"

#include <assert.h>
#include <stdio.h>

typedef struct
{
    chttpx_timer_t timer;
    unsigned expirations;
} client_t;

static void expire(void* owner)
{
    client_t* client = owner;
    assert(!client->timer.link);
    assert(!client->timer.next);
    ++client->expirations;
}

static void test_refresh_and_cancel(void)
{
    chttpx_timer_wheel_t wheel = {.cursor_ms = 912};
    client_t first = {0};
    client_t middle = {0};
    client_t last = {0};

    chttpx_timer_arm(&wheel, &first.timer, 1912, &first);
    chttpx_timer_arm(&wheel, &middle.timer, 1912, &middle);
    chttpx_timer_arm(&wheel, &last.timer, 1912, &last);
    chttpx_timer_cancel(&middle.timer);
    chttpx_timer_cancel(&middle.timer);

    /* Advance into the fine ring, then refresh just one connection. */
    chttpx_timer_advance(&wheel, 1911, expire);
    assert(!first.expirations && !last.expirations);
    chttpx_timer_arm(&wheel, &first.timer, 2911, &first);
    chttpx_timer_advance(&wheel, 1912, expire);
    assert(!first.expirations && last.expirations == 1);

    chttpx_timer_advance(&wheel, 2911, expire);
    chttpx_timer_advance(&wheel, 2911, expire);
    assert(first.expirations == 1 && last.expirations == 1);
    assert(!middle.expirations);
}

static void test_ring_wrap_and_stalled_loop(void)
{
    chttpx_timer_wheel_t wheel = {0};
    client_t short_lived = {0};
    client_t delayed = {0};
    client_t long_lived = {0};
    uint64_t turn = CHTTPX_TIMER_SECONDS * CHTTPX_TIMER_MILLISECONDS;

    /* All three deadlines map to the same seconds bucket. */
    chttpx_timer_arm(&wheel, &short_lived.timer, 1000, &short_lived);
    chttpx_timer_arm(&wheel, &delayed.timer, turn + 1000, &delayed);
    chttpx_timer_arm(&wheel, &long_lived.timer, 3 * turn + 1400, &long_lived);
    chttpx_timer_advance(&wheel, 1000, expire);
    assert(short_lived.expirations == 1 && !delayed.expirations && !long_lived.expirations);

    /* Catch up across multiple turns without firing the future timer early. */
    chttpx_timer_advance(&wheel, 3 * turn + 1399, expire);
    assert(delayed.expirations == 1 && !long_lived.expirations);
    chttpx_timer_advance(&wheel, 3 * turn + 1400, expire);
    assert(long_lived.expirations == 1);
}

int main(void)
{
    test_refresh_and_cancel();
    test_ring_wrap_and_stalled_loop();
    puts("timer wheel tests passed");
    return 0;
}
