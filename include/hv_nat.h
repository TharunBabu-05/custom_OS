#ifndef OUROS_HV_NAT_H
#define OUROS_HV_NAT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    HV_NAT_VMS=4,
    HV_NAT_FLOWS=32,
    HV_NAT_NEIGHBORS=8,
    HV_NAT_QUEUE=8,
    HV_NAT_FRAME_MAX=1514,
    HV_NAT_PORT_BASE=58000,
    HV_NAT_PORT_SPAN=1000
};

struct hv_nat_guest {
    bool active,have_mac,have_ip;
    uint8_t mac[6],ip[4];
};

struct hv_nat_flow {
    bool active;
    uint8_t protocol,vm_index;
    uint16_t guest_port,remote_port,host_port;
    uint8_t guest_mac[6],guest_ip[4],remote_ip[4];
    uint64_t expires_ms,last_used_ms;
};

struct hv_nat_neighbor {
    uint8_t ip[4],mac[6];
    uint64_t expires_ms;
};

struct hv_nat_pending {
    uint8_t next_hop[4];
    uint16_t bytes;
    uint64_t expires_ms;
    uint8_t packet[HV_NAT_FRAME_MAX-14];
};

struct hv_nat {
    bool uplink_active,have_gateway,have_dns;
    uint8_t uplink_mac[6],uplink_ip[4],uplink_mask[4],uplink_gateway[4],uplink_dns[4];
    uint16_t next_port_offset;
    uint8_t last_arp_ip[4];
    uint64_t last_arp_ms;
    struct hv_nat_guest guests[HV_NAT_VMS];
    struct hv_nat_flow flows[HV_NAT_FLOWS];
    struct hv_nat_neighbor neighbors[HV_NAT_NEIGHBORS];
    struct hv_nat_pending queue[HV_NAT_QUEUE];
    unsigned queue_head,queue_count;
    uint64_t tx_translated,rx_translated,dropped;
};

enum hv_nat_result {
    HV_NAT_DROP=0,
    HV_NAT_GUEST_REPLY=1,
    HV_NAT_PEER_FORWARD=2,
    HV_NAT_UPLINK_QUEUED=3
};

void hv_nat_reset(struct hv_nat *nat);
void hv_nat_set_uplink(struct hv_nat *nat,bool active,const uint8_t mac[6],const uint8_t ip[4],
                       const uint8_t mask[4],const uint8_t gateway[4],const uint8_t dns[4]);
void hv_nat_set_vm_active(struct hv_nat *nat,unsigned vm_index,bool active);
void hv_nat_clear_vm(struct hv_nat *nat,unsigned vm_index);
void hv_nat_observe_uplink(struct hv_nat *nat,const uint8_t *frame,size_t bytes,uint64_t now_ms);

enum hv_nat_result hv_nat_from_guest(struct hv_nat *nat,unsigned vm_index,const uint8_t *frame,size_t bytes,
                                       uint64_t now_ms,uint8_t *out_frame,size_t out_capacity,
                                       size_t *out_bytes,unsigned *peer_vm);
bool hv_nat_next_uplink(struct hv_nat *nat,uint64_t now_ms,uint8_t *out_frame,size_t out_capacity,size_t *out_bytes);
bool hv_nat_to_guest(struct hv_nat *nat,const uint8_t *frame,size_t bytes,uint64_t now_ms,
                     unsigned *dst_vm_index,uint8_t *out_frame,size_t out_capacity,size_t *out_bytes);
unsigned hv_nat_active_flows(const struct hv_nat *nat,uint64_t now_ms);
#endif
