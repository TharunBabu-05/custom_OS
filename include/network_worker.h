#ifndef OS_NETWORK_WORKER_H
#define OS_NETWORK_WORKER_H
#include <stdbool.h>
#include <stdint.h>

/* Cooperative boot-CPU workers. Only a running worker can pause. */
enum network_worker_slot { NETWORK_WORKER_DEFAULT, NETWORK_WORKER_WIRED, NETWORK_WORKER_COUNT };
bool network_worker_start_on(enum network_worker_slot, void (*entry)(void *), void *argument);
bool network_worker_active_on(enum network_worker_slot);
bool network_worker_stop_on(enum network_worker_slot);
bool network_worker_start(void (*entry)(void *), void *argument);
bool network_worker_active(void);
bool network_worker_pause(void);
bool network_worker_due(void);
void network_worker_service(void);
bool network_worker_stop(void);
/* One optional DMA backing page, held until hardware teardown is verified. */
struct memory_range;
bool network_worker_dma_alloc(struct memory_range window, uint64_t *physical);
bool network_worker_dma_free(uint64_t physical);
unsigned network_worker_dma_pages(void);
bool network_worker_test(bool with_user);
bool network_worker_cleanup_test(void);
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
bool udp_worker_test(void);
bool tcp_worker_test(void);
bool numbered_socket_test(void);
bool tcp_worker_slow_test(void);
bool network_uplink_test(void);
#endif
#endif
