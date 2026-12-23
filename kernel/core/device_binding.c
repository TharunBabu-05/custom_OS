#include "device_binding.h"

static bool unwind(struct device_binding *binding, enum device_remove mode)
{
    binding->state = DEVICE_QUIESCING;
    if (mode == DEVICE_SURPRISE) { binding->removal = mode; }
    while (binding->acquired) {
        const struct device_step *step = &binding->steps[binding->acquired - 1];
        if (!step->release(binding->context, binding->removal)) {
            binding->state = DEVICE_RETAINED;
            return false;
        }
        --binding->acquired;
    }
    *binding = (struct device_binding){0};
    return true;
}

bool device_attach(struct device_binding *binding, const struct device_step *steps, size_t count, void *context)
{
    if (!binding || !steps || !count || binding->state != DEVICE_DETACHED) { return false; }
    for (size_t i = 0; i < count; ++i) {
        if (!steps[i].acquire || !steps[i].release) { return false; }
    }
    *binding = (struct device_binding){.steps = steps, .context = context, .state = DEVICE_ATTACHING};
    for (size_t i = 0; i < count; ++i) {
        ++binding->acquired;
        if (!steps[i].acquire(context)) {
            (void)unwind(binding, DEVICE_ORDERLY);
            return false;
        }
    }
    binding->state = DEVICE_ATTACHED;
    return true;
}

bool device_detach(struct device_binding *binding, enum device_remove mode)
{
    if (!binding || binding->state == DEVICE_ATTACHING || binding->state == DEVICE_QUIESCING) { return false; }
    return unwind(binding, mode);
}
