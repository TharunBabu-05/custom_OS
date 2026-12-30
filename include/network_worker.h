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
/* A parked worker may supply an absolute deadline from its current
 * protocol state. Zero requests the normal poll or an immediate wake if
 * the worker previously parked with a deadline. */
bool network_worker_pause_until(uint64_t (*deadline)(void));
bool network_worker_polling(void);
uint64_t network_worker_deadline(void);
bool network_worker_due(void);
/* IRQ-safe: make a waiting worker due now, without waiting for its poll
 * interval. network_worker_kicked() says whether any kick is pending. */
void network_worker_kick(enum network_worker_slot);
/* After a socket write: queued data goes out now, not at the next poll. */
void network_worker_kick_all(void);
bool network_worker_kicked(void);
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
