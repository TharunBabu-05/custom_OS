#ifndef OUROS_INSTALLER_H
#define OUROS_INSTALLER_H
#include "block.h"
#include "fat32.h"
#include "ramfs.h"

#define INSTALLER_STATE_MAGIC "OUROSBT1"
#define INSTALLER_STATE_PATH  "/SLOTSTAT.BIN"

enum installer_boot_state {
    BOOT_STATE_STEADY=0,
    BOOT_STATE_STAGING=1,
    BOOT_STATE_TRIAL=2,
    BOOT_STATE_RECOVERED=3,
    BOOT_STATE_COMMITTING=4,
    BOOT_STATE_ARMED=5
};

struct installer_slot_state {
    uint32_t version,state,generation,active_slot,staged_slot,pending_slot;
    uint32_t attempts_left,active_sequence,staged_sequence,last_error;
    unsigned char active_digest[32],staged_digest[32];
    unsigned char active_signer[32],staged_signer[32];
    unsigned migration; /* Signed migration selector persisted through commit recovery. */
};

enum fs_result installer_boot_provenance(const struct block_device *device,unsigned partition,bool verify);
enum fs_result installer_read_state(const struct block_device *device,struct installer_slot_state *out);
void installer_print_slot_state(const struct installer_slot_state *);
enum fs_result installer_boot_reconcile(const struct block_device *device,unsigned booted_partition,bool trial,
                                        bool write_changes,struct installer_slot_state *state_out);
enum fs_result installer_install_spare(const struct block_device *target,struct fat32_volume *source_boot,
                                       const unsigned char *bundle,size_t bundle_bytes,
                                       unsigned fault_after_writes);
enum fs_result installer_stage_update(const struct block_device *target,const unsigned char *bundle,
                                      size_t bundle_bytes,unsigned fault_after_writes);
enum fs_result installer_commit(const struct block_device *target,unsigned observed_trial_partition,
                                unsigned fault_after_writes);
bool installer_trial_ready(const struct block_device *device,unsigned active_partition);
enum fs_result installer_arm_trial(const struct block_device *device,unsigned active_partition);
enum fs_result installer_rollback(const struct block_device *target);
enum fs_result installer_recover(const struct block_device *target,bool resync_inactive);

bool installer_boot_slot_from_autoboot(const struct block_device *device,unsigned *partition_out);
bool installer_command(const char *line,uintptr_t dtb);
enum fs_result installer_syscall_run(unsigned op,const char *target_name,const char *bundle_path,
                                     unsigned flags,unsigned cut_step,
                                     struct installer_slot_state *state_out);
#endif
