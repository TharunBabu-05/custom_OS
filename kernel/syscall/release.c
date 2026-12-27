#include "../process/process_internal.h"

static enum fs_result
resolve_user_path(const struct process *p, const char raw_path[256], char out[RAMFS_PATH_MAX], bool must_exist)
{
    char requested[RAMFS_PATH_MAX];
    size_t n = 0;
    while (n < 256 && raw_path[n]) {
        requested[n] = raw_path[n];
        ++n;
    }
    if (!n || n == 256) { return FS_INVALID_PATH; }
    requested[n] = 0;
    bool dir = false;
    enum fs_result r = vfs_resolve_in(process_root(p), p->cwd, requested, out, &dir, must_exist);
    if (r == FS_OK && must_exist && dir) { return FS_IS_DIR; }
    if (r == FS_OK && proc_unveiled(p)) { return FS_ACCESS; } /* task 577: no installs while unveiled */
    return r;
}

static bool copy_bounded_str(const char *src, size_t cap, char *out)
{
    size_t n = 0;
    while (n < cap && src[n]) {
        out[n] = src[n];
        ++n;
    }
    if (n == cap) { return false; }
    out[n] = 0;
    return true;
}

static int64_t release_error(enum fs_result r) { return r == FS_ACCESS ? UOS_EACCES : proc_numbered_error(r); }

static int64_t release_call(struct process *p, uint64_t op, uint64_t req_addr, uint64_t out_addr, uint64_t out_bytes)
{
    struct process *space = proc_address_space(p);
    if (space->uid || space->permissions != UOS_POLICY_ALL || p->namespaces.mount || proc_pid_namespace(p)) {
        audit_record(UOS_AUDIT_CAPABILITY, process_pid(space), space->uid, UOS_SYS_RELEASE);
        return UOS_EACCES;
    }
    if (op == UOS_REL_TRUST_LIST) {
        if (!out_addr || out_bytes != sizeof(struct uos_trust_info) || !proc_user_range(p, out_addr, out_bytes, true)) {
            return UOS_EFAULT;
        }
        struct uos_trust_info info = {0};
        enum fs_result r = package_trust_info(info.pins, &info.count, &info.epoch);
        if (r != FS_OK) { return release_error(r); }
        proc_user_copy(p, out_addr, &info, sizeof(info), true);
        return 0;
    }
    if (op < UOS_REL_TRUST_CLEAR || op > UOS_REL_PKG_ROLLBACK || !req_addr) { return UOS_ERROR; }
    struct uos_release_request req;
    if (!proc_user_range(p, req_addr, sizeof(req), false)) { return UOS_EFAULT; }
    proc_user_copy(p, req_addr, &req, sizeof(req), false);
    if (op >= UOS_REL_PKG_AVAILABLE) {
        bool report = op <= UOS_REL_PKG_PREVIEW;
        if (report && (out_bytes != sizeof(struct uos_pkg_report) || !proc_user_range(p, out_addr, out_bytes, true))) {
            return UOS_EFAULT;
        }
        if (!report && (out_addr || out_bytes)) { return UOS_ERROR; }
        if (op >= UOS_REL_PKG_APPLY && req.cut_step != 1) { return UOS_EACCES; }
        char name[sizeof(req.target)], version[sizeof(req.version)];
        if (!copy_bounded_str(req.target, sizeof(req.target), name) ||
            !copy_bounded_str(req.version, sizeof(req.version), version)) {
            return UOS_ERROR;
        }
        struct uos_pkg_report output = {0};
        enum fs_result result = package_ui((unsigned)op, req.flags, name, version, req.pin, &output);
        if (report && result == FS_OK) { proc_user_copy(p, out_addr, &output, sizeof(output), true); }
        return result == FS_OK ? 0 : release_error(result);
    }
    if (op == UOS_REL_OS_STATUS && !out_addr) { return UOS_EFAULT; }
    if (out_addr &&
        (op < UOS_REL_OS_STATUS || out_bytes != sizeof(struct uos_release_status) ||
         !proc_user_range(p, out_addr, out_bytes, true))) {
        return UOS_EFAULT;
    }
    enum fs_result r = FS_BAD_ARGUMENT;
    char p1[RAMFS_PATH_MAX], p2[RAMFS_PATH_MAX], target[32], version[32];
    if (op <= UOS_REL_TRUST_SAVE) {
        r = package_trust_update((unsigned)(op - UOS_REL_TRUST_LIST), req.pin);
        return r == FS_OK ? 0 : release_error(r);
    }
    if (op == UOS_REL_TRUST_ROTATE) {
        r = resolve_user_path(p, req.primary, p1, true);
        if (r == FS_OK) { r = package_rotate_file(p1); }
        return r == FS_OK ? 0 : release_error(r);
    }
    if (op == UOS_REL_PKG_REFRESH) {
        r = resolve_user_path(p, req.primary, p1, true);
        if (r == FS_OK && req.secondary[0]) { r = resolve_user_path(p, req.secondary, p2, true); }
        if (r == FS_OK) { r = package_refresh_file(p1, req.secondary[0] ? p2 : NULL); }
        return r == FS_OK ? 0 : release_error(r);
    }
    if (op == UOS_REL_PKG_INSTALL) {
        if (!copy_bounded_str(req.target, sizeof(req.target), target) ||
            !copy_bounded_str(req.version, sizeof(req.version), version)) {
            return UOS_ERROR;
        }
        r = resolve_user_path(p, req.primary, p1, true);
        if (r == FS_OK && req.secondary[0]) { r = resolve_user_path(p, req.secondary, p2, true); }
        if (r == FS_OK) {
            r = package_install_release(
                p1, req.secondary[0] ? p2 : NULL, target[0] ? target : NULL, version[0] ? version : NULL);
        }
        return r == FS_OK ? 0 : release_error(r);
    }
    if (!copy_bounded_str(req.target, sizeof(req.target), target) || !target[0]) { return UOS_ERROR; }
    const char *bundle = NULL;
    if (op == UOS_REL_OS_UPGRADE || (op == UOS_REL_OS_INSTALL && req.primary[0])) {
        r = resolve_user_path(p, req.primary, p1, true);
        if (r != FS_OK) { return release_error(r); }
        bundle = p1;
    }
    struct installer_slot_state st = {0};
    r = installer_syscall_run((unsigned)(op - UOS_REL_OS_STATUS + 8u), target, bundle, req.flags, req.cut_step, &st);
    if (r != FS_OK) { return release_error(r); }
    if (out_addr) {
        struct uos_release_status out = {
            .version = st.version,
            .state = st.state,
            .generation = st.generation,
            .active_slot = st.active_slot,
            .staged_slot = st.staged_slot,
            .pending_slot = st.pending_slot,
            .attempts_left = st.attempts_left,
            .active_sequence = st.active_sequence,
            .staged_sequence = st.staged_sequence,
            .last_error = st.last_error};
        proc_copy(out.active_digest, st.active_digest, 32);
        proc_copy(out.staged_digest, st.staged_digest, 32);
        proc_user_copy(p, out_addr, &out, sizeof(out), true);
    }
    return 0;
}

int64_t syscall_release(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2);
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_RELEASE: return release_call(p, a, b, c, ARCH_SYSCALL_ARG(f, 3));
        default: return UOS_ERROR;
    }
}
