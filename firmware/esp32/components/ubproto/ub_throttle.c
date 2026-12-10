// Bulk rate control while audio streams: see ub_throttle.h.
#include "ub_throttle.h"

void ub_throttle_init(ub_throttle_t *t, uint32_t start, uint32_t min, uint32_t max)
{
    t->min = min;
    t->max = max < min ? min : max;
    t->rate = start < t->min ? t->min : start > t->max ? t->max : start;
}

uint32_t ub_throttle_step(ub_throttle_t *t, const ub_throttle_signals_t *s)
{
    uint64_t r = t->rate;
    if (s->late >= UB_THROTTLE_LATE_MANY || s->net_drops > 0) {
        r /= 2;
    } else if (s->late >= UB_THROTTLE_LATE_SOME || s->empty >= UB_THROTTLE_EMPTY_BAD ||
               s->net_waits >= UB_THROTTLE_NET_WAITS) {
        r = r * 3 / 4;
    } else {
        uint64_t up = r / 20;
        r += up < 4096 ? 4096 : up;
    }
    if (r < t->min) {
        r = t->min;
    }
    if (r > t->max) {
        r = t->max;
    }
    t->rate = (uint32_t)r;
    return t->rate;
}
