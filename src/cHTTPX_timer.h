#ifndef CHTTPX_TIMER_H
#define CHTTPX_TIMER_H

#include <stddef.h>
#include <stdint.h>

/* The event loop is the sole owner of the wheel and all its links.
 * A timer lives inside its connection, so scheduling never allocates. */
typedef struct chttpx_timer
{
    uint64_t deadline_ms;
    void* owner;
    struct chttpx_timer* next;
    struct chttpx_timer** link;
} chttpx_timer_t;

/* Keep the current second at millisecond resolution. Future deadlines use
 * the seconds ring, with absolute times distinguishing successive turns. */
#define CHTTPX_TIMER_SECONDS 128
#define CHTTPX_TIMER_MILLISECONDS 1000

typedef struct
{
    uint64_t cursor_ms;
    chttpx_timer_t* seconds[CHTTPX_TIMER_SECONDS];
    chttpx_timer_t* milliseconds[CHTTPX_TIMER_MILLISECONDS];
} chttpx_timer_wheel_t;

static inline void chttpx_timer_cancel(chttpx_timer_t* timer)
{
    if (!timer->link)
        return;

    *timer->link = timer->next;
    if (timer->next)
        timer->next->link = timer->link;

    timer->link = NULL;
    timer->next = NULL;
}

static inline void chttpx_timer_link(chttpx_timer_t** bucket, chttpx_timer_t* timer)
{
    timer->link = bucket;
    timer->next = *bucket;
    if (timer->next)
        timer->next->link = &timer->next;

    *bucket = timer;
}

static inline void chttpx_timer_arm(chttpx_timer_wheel_t* wheel, chttpx_timer_t* timer, uint64_t deadline_ms, void* owner)
{
    if (deadline_ms <= wheel->cursor_ms)
        deadline_ms = wheel->cursor_ms + 1;

    if (timer->link && timer->deadline_ms == deadline_ms)
        return;

    chttpx_timer_cancel(timer);
    timer->deadline_ms = deadline_ms;
    timer->owner = owner;

    uint64_t second = deadline_ms / CHTTPX_TIMER_MILLISECONDS;
    if (second == wheel->cursor_ms / CHTTPX_TIMER_MILLISECONDS)
        chttpx_timer_link(&wheel->milliseconds[deadline_ms % CHTTPX_TIMER_MILLISECONDS], timer);
    else
        chttpx_timer_link(&wheel->seconds[second % CHTTPX_TIMER_SECONDS], timer);
}

/* Move only deadlines belonging to this turn into the fine-grained ring.
 * The callback may release the timer's owner as soon as it is unlinked. */
static inline void chttpx_timer_advance(chttpx_timer_wheel_t* wheel, uint64_t now_ms, void (*expire)(void*))
{
    uint64_t previous_ms = wheel->cursor_ms;
    if (now_ms <= previous_ms)
        return;

    wheel->cursor_ms = now_ms;
    uint64_t second = now_ms / CHTTPX_TIMER_MILLISECONDS;
    uint64_t previous_second = previous_ms / CHTTPX_TIMER_MILLISECONDS;

    /* A delayed event loop needs at most one complete turn of each ring.
     * Drain old millisecond slots before inserting this second's timers. */
    if (now_ms - previous_ms > CHTTPX_TIMER_MILLISECONDS)
        previous_ms = now_ms - CHTTPX_TIMER_MILLISECONDS;

    while (previous_ms < now_ms)
    {
        ++previous_ms;
        chttpx_timer_t** bucket = &wheel->milliseconds[previous_ms % CHTTPX_TIMER_MILLISECONDS];
        while (*bucket)
        {
            chttpx_timer_t* timer = *bucket;
            chttpx_timer_cancel(timer);
            expire(timer->owner);
        }
    }

    if (second - previous_second > CHTTPX_TIMER_SECONDS)
        previous_second = second - CHTTPX_TIMER_SECONDS;

    while (previous_second < second)
    {
        ++previous_second;
        chttpx_timer_t* timer = wheel->seconds[previous_second % CHTTPX_TIMER_SECONDS];
        while (timer)
        {
            chttpx_timer_t* next = timer->next;
            if (timer->deadline_ms / CHTTPX_TIMER_MILLISECONDS <= second)
            {
                chttpx_timer_cancel(timer);
                if (timer->deadline_ms <= now_ms)
                    expire(timer->owner);
                else
                    chttpx_timer_link(&wheel->milliseconds[timer->deadline_ms % CHTTPX_TIMER_MILLISECONDS], timer);
            }

            timer = next;
        }
    }
}

#endif
