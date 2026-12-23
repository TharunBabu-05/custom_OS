#include "user_timers.h"
#include <assert.h>
#include <stdio.h>

static void clock_cases(void)
{
    int64_t token = user_timer_open(1);
    assert(token > 0);
    struct uos_timer_info_us info = {0};
    uint64_t pending = 99;
    assert(!user_timer_arm(1, token, 100, 7, 0, false));
    assert(user_timer_read(1, token, 106, &pending) == UOS_EAGAIN && pending == 99);
    assert(user_timer_arm(1, token, 106, 0, 0, false) == UOS_ERROR);
    assert(!user_timer_info(1, token, 107, &info) && !info.deadline_us && info.pending == 1);
    assert(!user_timer_read(1, token, 900, &pending) && pending == 1);
    assert(user_timer_read(1, token, 900, &pending) == UOS_EAGAIN);

    assert(!user_timer_arm(1, token, 1000, 500, 120, true));
    assert(!user_timer_info(1, token, 1000, &info) && info.pending == 5 && info.deadline_us == 1100);
    assert(!user_timer_info(1, token, 1360, &info) && info.pending == 8 && info.deadline_us == 1460);
    assert(!user_timer_read(1, token, 1360, &pending) && pending == 8);
    assert(!user_timer_info(1, token, 1360, &info) && !info.pending && info.deadline_us == 1460);
    assert(!user_timer_disarm(1, token));
    assert(!user_timer_info(1, token, 9000, &info) && !info.pending && !info.deadline_us && !info.interval_us);

    assert(user_timer_arm(1, token, 0, 1000ULL * UOS_TIMER_MAX_MS + 1, 0, true) == UOS_ERROR);
    assert(user_timer_arm(1, token, UINT64_MAX - 1, 2, 0, false) == UOS_ERROR);
    assert(!user_timer_arm(1, token, UINT64_MAX - 1, 1, 1, false));
    assert(!user_timer_info(1, token, UINT64_MAX, &info) && info.pending == 1 && !info.deadline_us);
    assert(!user_timer_arm(1, token, UINT64_MAX, 1, 1, true));
    assert(!user_timer_read(1, token, UINT64_MAX, &pending) && pending == UINT64_MAX);
    assert(!user_timer_close(1, token));
}

static void owner_cases(void)
{
    int64_t tokens[UOS_TIMER_MAX];
    for (unsigned i = 0; i < UOS_TIMER_MAX; ++i) {
        unsigned owner = i / UOS_TIMER_OWNER_MAX + 1;
        tokens[i] = user_timer_open(owner);
        assert(tokens[i] > 0);
        assert(!user_timer_arm(owner, tokens[i], 0, UOS_TIMER_MAX - i, 0, false));
        if (i == UOS_TIMER_OWNER_MAX - 1) { assert(user_timer_open(1) == UOS_ENOSPC); }
    }
    assert(user_timers_count() == UOS_TIMER_MAX && user_timer_open(99) == UOS_ENOSPC);
    struct uos_timer_info_us info = {.pending = 37};
    assert(user_timer_info(2, tokens[0], 0, &info) == UOS_EBADF && info.pending == 37);
    assert(user_timer_disarm(99, tokens[0]) == UOS_EBADF);
    assert(user_timer_close(99, tokens[0]) == UOS_EBADF);
    user_timers_close_owner(1);
    assert(user_timers_count() == UOS_TIMER_MAX - UOS_TIMER_OWNER_MAX);
    for (unsigned deadline = 1; deadline <= UOS_TIMER_MAX - UOS_TIMER_OWNER_MAX; ++deadline) {
        assert(user_timers_next_deadline() == deadline);
        user_timers_expire(deadline, NULL);
        unsigned i = UOS_TIMER_MAX - deadline;
        uint64_t count = 0;
        assert(!user_timer_read(i / UOS_TIMER_OWNER_MAX + 1, tokens[i], deadline, &count) && count == 1);
    }
    assert(!user_timers_next_deadline());
    int64_t replacement = user_timer_open(1);
    assert(replacement > 0 && replacement != tokens[0]);
    assert(user_timer_close(1, tokens[0]) == UOS_EBADF);
    assert(!user_timer_close(1, replacement) && user_timer_close(1, replacement) == UOS_EBADF);
    for (unsigned owner = 2; owner <= UOS_TIMER_MAX / UOS_TIMER_OWNER_MAX; ++owner) { user_timers_close_owner(owner); }
    assert(!user_timers_count());
}

static uint64_t notification_mask;
static unsigned notifications;
static void alarm(uint64_t owner)
{
    assert(owner && owner < 64);
    notification_mask |= 1ULL << owner;
    ++notifications;
}

static void deadline_cases(void)
{
    uint64_t a = (uint64_t)user_timer_open(1), b = (uint64_t)user_timer_open(2), c = (uint64_t)user_timer_open(3);
    assert(!user_timer_arm(1, a, 0, 45, 0, false));
    assert(!user_timer_arm(2, b, 0, 15, 15, false));
    assert(!user_timer_arm(3, c, 0, 55, 0, false));
    assert(!user_timer_notify(1, a, true) && !user_timer_notify(2, b, true));
    assert(user_timer_notify(2, a, false) == UOS_EBADF);
    assert(user_timers_next_deadline() == 15);
    user_timers_expire(14, alarm);
    assert(!notifications && user_timers_next_deadline() == 15);
    assert(!user_timer_arm(3, c, 0, 10, 0, false) && user_timers_next_deadline() == 10);
    user_timers_expire(10, alarm);
    assert(!notifications && user_timers_next_deadline() == 15);
    uint64_t count = 0;
    assert(!user_timer_read(2, b, 30, &count) && count == 2 && user_timers_next_deadline() == 45);
    user_timers_expire(45, alarm);
    assert(notifications == 2 && notification_mask == 6 && user_timers_next_deadline() == 60);
    assert(!user_timer_read(1, a, 45, &count) && count == 1);
    assert(!user_timer_read(2, b, 45, &count) && count == 1);
    assert(!user_timer_disarm(2, b) && !user_timers_next_deadline());
    user_timers_expire(500, alarm);
    assert(notifications == 2);
    assert(!user_timer_arm(1, a, 500, 30, 0, false) && !user_timer_arm(2, b, 500, 40, 0, false));
    user_timers_close_owner(1);
    assert(user_timers_next_deadline() == 540);
    assert(!user_timer_close(2, b) && !user_timer_close(3, c) && !user_timers_next_deadline());
}

int main(void)
{
    clock_cases();
    owner_cases();
    deadline_cases();
    puts("PASS: timer arithmetic, quotas, deadline ordering, cancellation, coalesced notifications and expiry counts.");
}
