#ifndef OUROS_DEVICE_BINDING_H
#define OUROS_DEVICE_BINDING_H

#include <stdbool.h>
#include <stddef.h>

enum device_remove { DEVICE_ORDERLY, DEVICE_SURPRISE };
enum device_state { DEVICE_DETACHED, DEVICE_ATTACHING, DEVICE_ATTACHED, DEVICE_QUIESCING, DEVICE_RETAINED };
struct device_step {
    bool (*acquire)(void *);
    /* Undo even a partial acquire. A failure retains this step and its prerequisites. */
    bool (*release)(void *, enum device_remove);
};
struct device_binding {
    const struct device_step *steps;
    void *context;
    size_t acquired;
    enum device_state state;
    enum device_remove removal;
};

/* Serialize calls in the owning driver. Steps live until detach succeeds. */
bool device_attach(struct device_binding *, const struct device_step *, size_t, void *);
bool device_detach(struct device_binding *, enum device_remove);
#endif
