#include "user_timers.h"
#include "deadline_queue.h"

enum { TIMER_SLOT_BITS = 6 };
_Static_assert(UOS_TIMER_MAX == (1u << TIMER_SLOT_BITS), "timer handle slot layout");
_Static_assert(UOS_TIMER_MAX <= 64, "notification mask width");
struct timer_slot {
    uint64_t token, owner;
    struct uos_timer_info_us info;
    struct deadline_entry deadline;
    bool notify;
};
static struct timer_slot timers[UOS_TIMER_MAX];
static struct deadline_queue deadlines = {.capacity = UOS_TIMER_MAX};
static uint64_t sequence, notify_pending;

static void disarm(struct timer_slot *slot)
{
    deadline_remove(&slot->deadline);
    notify_pending &= ~(1ULL << (slot - timers));
    slot->info = (struct uos_timer_info_us){0};
}

static struct timer_slot *find(uint64_t owner, uint64_t token)
{
    struct timer_slot *slot = &timers[token & (UOS_TIMER_MAX - 1)];
    return owner && token && slot->token == token && slot->owner == owner ? slot : NULL;
}

int64_t user_timer_open(uint64_t owner)
{
    if (!owner) { return UOS_ERROR; }
    unsigned free_slot = UOS_TIMER_MAX, count = 0;
    for (unsigned i = 0; i < UOS_TIMER_MAX; ++i) {
        if (timers[i].owner == owner) { ++count; }
        if (!timers[i].owner && free_slot == UOS_TIMER_MAX) { free_slot = i; }
    }
    if (count >= UOS_TIMER_OWNER_MAX || free_slot == UOS_TIMER_MAX ||
        sequence == ((uint64_t)INT64_MAX >> TIMER_SLOT_BITS)) {
        return UOS_ENOSPC;
    }
    uint64_t token = (++sequence << TIMER_SLOT_BITS) | free_slot;
    timers[free_slot] = (struct timer_slot){.token = token, .owner = owner};
    return (int64_t)token;
}

int64_t user_timer_arm(uint64_t owner, uint64_t token, uint64_t now, uint64_t value, uint64_t interval, bool absolute)
{
    struct timer_slot *slot = find(owner, token);
    if (!slot) { return UOS_EBADF; }
    if (!value || interval > 1000ULL * UOS_TIMER_MAX_MS) { return UOS_ERROR; }
    uint64_t deadline = value;
    if (absolute) {
        if (value > now && value - now > 1000ULL * UOS_TIMER_MAX_MS) { return UOS_ERROR; }
    } else {
        if (value > 1000ULL * UOS_TIMER_MAX_MS || value > UINT64_MAX - now) { return UOS_ERROR; }
        deadline = now + value;
    }
    disarm(slot);
    if (!deadline_insert(&deadlines, &slot->deadline, deadline, slot->token)) { return UOS_ENOSPC; }
    slot->info = (struct uos_timer_info_us){.deadline_us = deadline, .interval_us = interval};
    return 0;
}

int64_t user_timer_disarm(uint64_t owner, uint64_t token)
{
    struct timer_slot *slot = find(owner, token);
    if (!slot) { return UOS_EBADF; }
    disarm(slot);
    return 0;
}

static void update(struct timer_slot *slot, uint64_t now)
{
    struct uos_timer_info_us *timer = &slot->info;
    if (!timer->deadline_us || now < timer->deadline_us) { return; }
    deadline_remove(&slot->deadline);
    if (slot->notify) { notify_pending |= 1ULL << (slot - timers); }
    uint64_t elapsed = now - timer->deadline_us, period = timer->interval_us;
    uint64_t count = period ? 1 + elapsed / period : 1;
    if (count > UINT64_MAX - timer->pending) {
        timer->pending = UINT64_MAX;
    } else {
        timer->pending += count;
    }
    uint64_t advance = period ? period - elapsed % period : 0;
    timer->deadline_us = advance && advance <= UINT64_MAX - now ? now + advance : 0;
    if (timer->deadline_us) {
        /* This slot just freed its previous entry. */
        (void)deadline_insert(&deadlines, &slot->deadline, timer->deadline_us, slot->token);
    }
}

int64_t user_timer_info(uint64_t owner, uint64_t token, uint64_t now, struct uos_timer_info_us *out)
{
    struct timer_slot *slot = find(owner, token);
    if (!slot) { return UOS_EBADF; }
    update(slot, now);
    *out = slot->info;
    return 0;
}

int64_t user_timer_read(uint64_t owner, uint64_t token, uint64_t now, uint64_t *out)
{
    struct timer_slot *slot = find(owner, token);
    if (!slot) { return UOS_EBADF; }
    update(slot, now);
    if (!slot->info.pending) { return UOS_EAGAIN; }
    *out = slot->info.pending;
    slot->info.pending = 0;
    return 0;
}

int64_t user_timer_close(uint64_t owner, uint64_t token)
{
    struct timer_slot *slot = find(owner, token);
    if (!slot) { return UOS_EBADF; }
    disarm(slot);
    *slot = (struct timer_slot){0};
    return 0;
}

int64_t user_timer_notify(uint64_t owner, uint64_t token, bool enabled)
{
    struct timer_slot *slot = find(owner, token);
    if (!slot) { return UOS_EBADF; }
    slot->notify = enabled;
    if (!enabled) { notify_pending &= ~(1ULL << (slot - timers)); }
    return 0;
}

uint64_t user_timers_next_deadline(void)
{
    const struct deadline_entry *first = deadline_first(&deadlines);
    return first ? first->at : 0;
}

void user_timers_expire(uint64_t now, void (*notify)(uint64_t owner))
{
    struct deadline_entry *first;
    while ((first = deadline_first(&deadlines)) && first->at <= now) {
        update((struct timer_slot *)((char *)first - offsetof(struct timer_slot, deadline)), now);
    }
    while (notify && notify_pending) {
        unsigned i = (unsigned)__builtin_ctzll(notify_pending);
        notify_pending &= notify_pending - 1;
        notify(timers[i].owner);
    }
}

void user_timers_close_owner(uint64_t owner)
{
    if (!owner) { return; }
    for (unsigned i = 0; i < UOS_TIMER_MAX; ++i) {
        if (timers[i].owner == owner) {
            disarm(&timers[i]);
            timers[i] = (struct timer_slot){0};
        }
    }
}

unsigned user_timers_count(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < UOS_TIMER_MAX; ++i) { count += timers[i].owner != 0; }
    return count;
}
