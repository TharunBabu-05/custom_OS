#include "../process/process_internal.h"

static int64_t restrict_policy(struct process *p, uint64_t permissions)
{
    int64_t valid = syscall_policy_narrow(p->permissions, permissions);
    if (valid) { return valid; }
    unsigned lost = p->permissions & ~(unsigned)permissions;
    if ((lost & UOS_ALLOW_FILE_WRITE) && !user_vm_restrict(&p->vm, p->asid)) { return UOS_ERROR; }
    p->permissions = (unsigned)permissions;
    if (lost & UOS_ALLOW_NETWORK) {
        for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
            if (proc_numbered_socket(p->numbered[i].kind)) { proc_numbered_close(p, i); }
        }
        proc_close_sockets(p->owner);
    }
    if (lost & UOS_ALLOW_FILE_WRITE) {
        for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) {
            if (p->numbered[i].kind != FD_FILE) { continue; }
            struct kfile_status status;
            if (kfile_stat(proc_numbered_owner(p->owner), p->numbered[i].token, &status) == FS_OK &&
                (status.flags & KFILE_WRITE)) {
                proc_numbered_close(p, i);
            }
        }
        (void)kfile_close_writers(p->owner);
    }
    if (lost & (UOS_ALLOW_FILE_WRITE | UOS_ALLOW_FD_PASS)) {
        unsigned i = 0;
        while (i < p->inbox_count) {
            const struct uos_message *message = &p->inbox[i].message;
            if (message->handle && !proc_can_pass_file(p, message->rights)) {
                proc_ipc_drop_entry(p, i);
            } else {
                ++i;
            }
        }
    }
    return 0;
}

static int64_t restrict_syscalls(struct process *p, uint64_t address, uint64_t bytes)
{
    struct uos_syscall_filter update = {0};
    if (!syscall_filter_size_valid(bytes)) { return UOS_ERROR; }
    if (!proc_user_range(p, address, bytes, false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &update, bytes, false);
    return syscall_filter_merge(&p->syscall_filter, &update);
}

unsigned proc_syscall_rule(const uint8_t *rules, const struct exception_frame *f)
{
    if (!rules || arch_frame_trap(f) != ARCH_TRAP_SYSCALL) { return 0; }
    return syscall_filter_rule((const struct uos_syscall_filter *)rules, ARCH_SYSCALL_NUMBER(f));
}

static void account_environment(struct process *p)
{
    proc_copy(p->cwd, "/", 2);
    app_env_init(&p->environment);
    char home[RAMFS_PATH_MAX];
    if (accounts_home(p->uid, p->gid, home)) {
        proc_copy(p->cwd, home, proc_length(home) + 1);
        (void)app_env_set(&p->environment, "HOME", home);
    }
}

static int64_t assume_account(struct process *p, uint64_t address, bool confined)
{
    if (p != proc_address_space(p) || p->uid || p->namespaces.ipc || p->namespaces.mount || proc_pid_namespace(p) ||
        proc_has_children() || proc_thread_count(p) || p->stdin_handle || p->stdout_handle || p->pipe_stage) {
        return UOS_EACCES;
    }
    struct uos_assume_account request;
    if (!proc_user_range(p, address, sizeof(request), false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &request, sizeof(request), false);
    struct uos_credentials account;
    if (!accounts_lookup(request.name, &account)) { return UOS_EACCES; }
    char home[RAMFS_PATH_MAX];
    if (confined && (!account.uid || !accounts_home(account.uid, account.gid, home))) { return UOS_EACCES; }
    /* Carry only the pipes or PTY selected as the new account's terminal. */
    for (unsigned i = 0; i < 3; ++i) {
        if (p->numbered[i].kind != FD_LOCAL || !(p->numbered[i].flags & (NUMBERED_PIPE | NUMBERED_PTY))) {
            return UOS_EACCES;
        }
    }
    if (!user_vm_restrict(&p->vm, p->asid)) { return UOS_EBUSY; }
    int64_t changed = restrict_policy(p, p->permissions & account.capabilities);
    if (changed) { return changed; }
    for (unsigned i = 3; i < UOS_NUMBERED_FD_MAX; ++i) { proc_numbered_close(p, i); }
    proc_close_process_files(p->owner);
    proc_close_sockets(p->owner);
    proc_ipc_discard(p);
    keyring_drop(p->owner);
    p->uid = account.uid;
    p->gid = account.gid;
    p->cred = (struct proc_credentials){0};
    p->file_mask = 077;
    account_environment(p);
    if (confined) {
        p->namespaces.mount = p->owner;
        proc_copy(p->namespaces.root, home, proc_length(home) + 1);
        proc_copy(p->cwd, home, proc_length(home) + 1);
        (void)app_env_set(&p->environment, "HOME", "/");
    }
    return 0;
}

/* Real, effective and saved IDs (task 549), POSIX setresuid rules. */
static void current_ids(const struct process *p, struct uos_resid *ids)
{
    *ids = (struct uos_resid){p->uid, p->uid, p->uid, p->gid, p->gid, p->gid};
    if (p->cred.split) {
        ids->ruid = p->cred.ruid;
        ids->suid = p->cred.suid;
        ids->rgid = p->cred.rgid;
        ids->sgid = p->cred.sgid;
    }
}

static bool id_allowed(uint32_t next, uint32_t real, uint32_t effective, uint32_t saved, bool privileged)
{ return next == UOS_ID_KEEP || privileged || next == real || next == effective || next == saved; }

static int64_t set_ids(struct process *p, uint64_t address)
{
    if (p != proc_address_space(p) || proc_thread_count(p)) { return UOS_EBUSY; }
    struct uos_resid next, ids;
    if (!proc_user_range(p, address, sizeof(next), false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &next, sizeof(next), false);
    current_ids(p, &ids);
    bool root = !ids.euid;
    if (!id_allowed(next.ruid, ids.ruid, ids.euid, ids.suid, root) ||
        !id_allowed(next.euid, ids.ruid, ids.euid, ids.suid, root) ||
        !id_allowed(next.suid, ids.ruid, ids.euid, ids.suid, root) ||
        !id_allowed(next.rgid, ids.rgid, ids.egid, ids.sgid, root) ||
        !id_allowed(next.egid, ids.rgid, ids.egid, ids.sgid, root) ||
        !id_allowed(next.sgid, ids.rgid, ids.egid, ids.sgid, root)) {
        audit_record(UOS_AUDIT_LOGIN, process_pid(p), p->uid, 0);
        proc_secmon(p, SECMON_PRIV, SECMON_REFUSED, 0, next.euid, NULL); /* task 597 */
        return UOS_EACCES;
    }
    if (next.euid != UOS_ID_KEEP) { proc_secmon(p, SECMON_PRIV, 0, 0, next.euid, NULL); }
    uint32_t *fields[6] = {&ids.ruid, &ids.euid, &ids.suid, &ids.rgid, &ids.egid, &ids.sgid};
    const uint32_t values[6] = {next.ruid, next.euid, next.suid, next.rgid, next.egid, next.sgid};
    for (unsigned i = 0; i < 6; ++i) {
        if (values[i] != UOS_ID_KEEP) { *fields[i] = values[i]; }
    }
    p->uid = ids.euid;
    p->gid = ids.egid;
    p->cred.ruid = ids.ruid;
    p->cred.suid = ids.suid;
    p->cred.rgid = ids.rgid;
    p->cred.sgid = ids.sgid;
    p->cred.split = true;
    vfs_identity(p->uid, p->gid);
    vfs_identity_groups(p->cred.groups, p->cred.group_count);
    return 0;
}

static int64_t set_groups(struct process *p, uint64_t address)
{
    struct uos_groups next;
    if (p != proc_address_space(p) || proc_thread_count(p)) { return UOS_EBUSY; }
    if (p->uid) { return UOS_EACCES; }
    if (!proc_user_range(p, address, sizeof(next), false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, &next, sizeof(next), false);
    if (next.count > UOS_GROUPS_MAX) { return UOS_ERROR; }
    p->cred.group_count = next.count;
    for (unsigned i = 0; i < next.count; ++i) { p->cred.groups[i] = next.gids[i]; }
    vfs_identity_groups(p->cred.groups, p->cred.group_count);
    return 0;
}

static int64_t credential_call(struct process *p, uint64_t action, uint64_t address)
{
    struct process *space = proc_address_space(p);
    if (action == UOS_CREDENTIAL_INFO) {
        struct uos_credentials info = {.uid = space->uid, .gid = space->gid, .capabilities = space->permissions};
        if (!proc_user_range(p, address, sizeof(info), true)) { return UOS_EFAULT; }
        proc_user_copy(p, address, &info, sizeof(info), true);
        return 0;
    }
    if (action == UOS_CREDENTIAL_ASSUME || action == UOS_CREDENTIAL_ASSUME_HOME) {
        return assume_account(p, address, action == UOS_CREDENTIAL_ASSUME_HOME);
    }
    if (action == UOS_CREDENTIAL_SETRES) { return set_ids(p, address); }
    if (action == UOS_CREDENTIAL_SETGROUPS) { return set_groups(p, address); }
    if (action == UOS_CREDENTIAL_GETRES || action == UOS_CREDENTIAL_GETGROUPS) {
        size_t bytes = action == UOS_CREDENTIAL_GETRES ? sizeof(struct uos_resid) : sizeof(struct uos_groups);
        if (!proc_user_range(p, address, bytes, true)) { return UOS_EFAULT; }
        struct uos_resid ids;
        struct uos_groups groups = {.count = space->cred.group_count};
        current_ids(space, &ids);
        for (unsigned i = 0; i < groups.count; ++i) { groups.gids[i] = space->cred.groups[i]; }
        proc_user_copy(p, address, action == UOS_CREDENTIAL_GETRES ? (void *)&ids : (void *)&groups, bytes, true);
        return 0;
    }
    if (action != UOS_CREDENTIAL_LOGIN || !proc_user_range(p, address, sizeof(struct uos_login), false)) {
        return UOS_EFAULT;
    }
    if (p->namespaces.ipc || p->namespaces.mount || proc_pid_namespace(p)) { return UOS_EACCES; }
    if (p != space || proc_current != proc_terminal_owner_on(p->vt) || !proc_terminal_can_read(p) || p->stdin_handle ||
        p->stdout_handle || p->pipe_stage || proc_has_children() || proc_thread_count(p)) {
        return UOS_EACCES;
    }
    struct uos_login request;
    struct uos_credentials result;
    proc_user_copy(p, address, &request, sizeof(request), false);
    bool ok = request.bytes && request.bytes <= sizeof(request.password) &&
        accounts_authenticate(request.name, request.password, request.bytes, &result);
    crypto_wipe(&request, sizeof(request));
    proc_secmon(p, SECMON_AUTH, ok ? 0 : SECMON_REFUSED, 0, 0, NULL); /* task 597 */
    if (!ok) {
        audit_record(UOS_AUDIT_LOGIN, process_pid(p), p->uid, 0);
        return UOS_EACCES;
    }
    if (!user_vm_restrict(&p->vm, p->asid)) { return UOS_EBUSY; }
    int64_t changed = restrict_policy(p, p->permissions & result.capabilities);
    if (changed) { return changed; }
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX; ++i) { proc_numbered_close(p, i); }
    proc_close_process_files(p->owner);
    proc_close_sockets(p->owner);
    proc_ipc_discard(p);
    p->numbered[0] = (struct numbered_fd){.kind = FD_INPUT};
    p->numbered[1] = (struct numbered_fd){.kind = FD_OUTPUT};
    p->numbered[2] = (struct numbered_fd){.kind = FD_CONSOLE};
    keyring_drop(p->owner);
    p->uid = result.uid;
    p->gid = result.gid;
    p->cred = (struct proc_credentials){0};
    p->file_mask = 077;
    account_environment(p);
    return 0;
}

static int64_t attest_call(struct process *p, uint64_t op, uint64_t argument, uint64_t output)
{
    if (p->namespaces.mount || proc_pid_namespace(p)) { return UOS_EACCES; }
    if (op == UOS_ATTEST_QUOTE) {
        unsigned char nonce[32];
        struct uos_attestation reply;
        if (!proc_user_range(p, argument, sizeof(nonce), false) || !proc_user_range(p, output, sizeof(reply), true)) {
            return UOS_EFAULT;
        }
        proc_user_copy(p, argument, nonce, sizeof(nonce), false);
        attest_quote(nonce, &reply);
        proc_user_copy(p, output, &reply, sizeof(reply), true);
        return 0;
    }
    if (op == UOS_ATTEST_EVENT) {
        struct uos_measurement event;
        if (!proc_user_range(p, output, sizeof(event), true)) { return UOS_EFAULT; }
        if (!attest_event(argument, &event)) { return UOS_ENOENT; }
        proc_user_copy(p, output, &event, sizeof(event), true);
        return 0;
    }
    return UOS_ERROR;
}

/* P-256 runs as preemptible kernel work while the caller waits (task 526). */
static void key_compute(struct process *p, struct exception_frame *f, struct keyring_job *job)
{
    if (!proc_compute(p, f, keyring_run, job, sizeof(*job))) { keyring_run(job); }
}

static int64_t keyctl_call(struct process *p, struct exception_frame *f)
{
    struct key_identity who = {
        .owner = p->owner,
        .uid = p->uid,
        .private_only = p->permissions != UOS_POLICY_ALL || p->namespaces.ipc || p->namespaces.mount};
    uint64_t op = ARCH_SYSCALL_ARG(f, 0), id = ARCH_SYSCALL_ARG(f, 1), input = ARCH_SYSCALL_ARG(f, 2),
             output = ARCH_SYSCALL_ARG(f, 3);
    if (op == UOS_KEY_IMPORT || op == UOS_KEY_GENERATE) {
        struct uos_key_spec spec;
        if (!proc_user_range(p, id, sizeof(spec), false)) { return UOS_EFAULT; }
        proc_user_copy(p, id, &spec, sizeof(spec), false);
        if (op == UOS_KEY_GENERATE && proc_entropy_dtb) { (void)platform_rng_prepare(proc_entropy_dtb); }
        int64_t result = keyring_add(who, &spec, op == UOS_KEY_GENERATE);
        crypto_wipe(&spec, sizeof(spec));
        return result;
    }
    if (op == UOS_KEY_FIND) {
        char name[UOS_KEY_NAME];
        if (!input || input >= sizeof(name)) { return UOS_ERROR; }
        if (!proc_user_range(p, id, input, false)) { return UOS_EFAULT; }
        proc_user_copy(p, id, name, input, false);
        for (unsigned i = 0; i < input; ++i) {
            if (!name[i]) { return UOS_ERROR; }
        }
        name[input] = 0;
        return keyring_find(who, name);
    }
    if (op == UOS_KEY_REVOKE) { return keyring_revoke(who, id); }
    unsigned char reply[72];
    int64_t result;
    struct keyring_job job;
    if (op == UOS_KEY_PUBLIC) {
        if (!proc_user_range(p, input, 64, true)) { return UOS_EFAULT; }
        result = keyring_prepare(who, id, NULL, &job);
        if (!result) {
            key_compute(p, f, &job);
            result = job.ok ? 0 : UOS_ERROR;
            if (!result) { proc_user_copy(p, input, job.output, 64, true); }
        }
        crypto_wipe(&job, sizeof(job));
    } else if (op == UOS_KEY_SIGN) {
        unsigned char hash[32];
        if (!proc_user_range(p, input, sizeof(hash), false) || !proc_user_range(p, output, sizeof(reply), true)) {
            return UOS_EFAULT;
        }
        proc_user_copy(p, input, hash, sizeof(hash), false);
        if (proc_entropy_dtb) { (void)platform_rng_prepare(proc_entropy_dtb); }
        result = keyring_prepare(who, id, hash, &job);
        if (!result) {
            key_compute(p, f, &job);
            result = job.ok ? (int64_t)job.bytes : UOS_EAGAIN;
            if (result > 0) { proc_user_copy(p, output, job.output, (size_t)result, true); }
        }
        crypto_wipe(&job, sizeof(job));
    } else if (op == UOS_KEY_MAC) {
        unsigned char message[UOS_KEY_MESSAGE_MAX];
        uint64_t proc_length = ARCH_SYSCALL_ARG(f, 4);
        if (proc_length > sizeof(message)) { return UOS_ERROR; }
        if ((proc_length && !proc_user_range(p, input, proc_length, false)) || !proc_user_range(p, output, 32, true)) {
            return UOS_EFAULT;
        }
        if (proc_length) { proc_user_copy(p, input, message, proc_length, false); }
        result = keyring_mac(who, id, message, proc_length, reply);
        crypto_wipe(message, proc_length);
        if (!result) { proc_user_copy(p, output, reply, 32, true); }
    } else {
        return UOS_ERROR;
    }
    crypto_wipe(reply, sizeof(reply));
    return result;
}

static int64_t audit_call(struct process *p, uint64_t op, uint64_t argument, uint64_t output)
{
    if (p->uid || p->permissions != UOS_POLICY_ALL || p->namespaces.mount || proc_pid_namespace(p)) {
        return UOS_EACCES;
    }
    switch (op) {
        case UOS_AUDIT_STATUS: {
            struct uos_audit_status status;
            if (!proc_user_range(p, argument, sizeof(status), true)) { return UOS_EFAULT; }
            audit_status(&status);
            proc_user_copy(p, argument, &status, sizeof(status), true);
            return 0;
        }
        case UOS_AUDIT_VERIFY: {
            unsigned char expected[32];
            if (argument && !proc_user_range(p, argument, sizeof(expected), false)) { return UOS_EFAULT; }
            if (argument) { proc_user_copy(p, argument, expected, sizeof(expected), false); }
            return audit_verify(argument ? expected : NULL) ? 0 : UOS_ERROR;
        }
        case UOS_AUDIT_READ: {
            struct uos_audit_record record;
            if (!proc_user_range(p, output, sizeof(record), true)) { return UOS_EFAULT; }
            if (!audit_read(argument, &record)) { return UOS_ENOENT; }
            proc_user_copy(p, output, &record, sizeof(record), true);
            return 0;
        }
        case UOS_AUDIT_FLUSH: return audit_flush() ? 0 : UOS_ERROR;
        default: return UOS_ERROR;
    }
}

int64_t syscall_security(struct process *p, struct exception_frame *f)
{
    uint64_t a = ARCH_SYSCALL_ARG(f, 0), b = ARCH_SYSCALL_ARG(f, 1), c = ARCH_SYSCALL_ARG(f, 2);
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_POLICY_GET: {
            const struct process *target = proc_owned_child(a);
            return target ? (int64_t)target->permissions : UOS_ECHILD;
        }
        case UOS_SYS_POLICY_RESTRICT:
            if (a == UOS_POLICY_UNVEIL) { return proc_unveil_call(p, b, c, ARCH_SYSCALL_ARG(f, 3)); }
            if (a == UOS_POLICY_FILTER_EXEC) { return proc_exec_filter_call(p, b, c); }
            return a == UOS_POLICY_FILTER ? restrict_syscalls(p, b, c) : restrict_policy(p, a);
        case UOS_SYS_CREDENTIALS: return credential_call(p, a, b);
        case UOS_SYS_ATTEST: return attest_call(p, a, b, c);
        case UOS_SYS_KEYCTL: return keyctl_call(p, f);
        case UOS_SYS_AUDIT: return audit_call(p, a, b, c);
        case UOS_SYS_UTC_TIME: {
            if (!proc_user_range(p, a, sizeof(struct uos_utc_time), true)) { return UOS_EFAULT; }
            struct utc_sample now;
            if (system_utc(&now) != UTC_OK) { return UOS_ENOTIME; }
            struct uos_utc_time out = {now.seconds, now.age, now.remaining};
            proc_user_copy(p, a, &out, sizeof(out), true);
            return 0;
        }
        case UOS_SYS_TRUST_CHECK: {
            unsigned char digest[32];
            if (!proc_user_range(p, a, sizeof(digest), false)) { return UOS_EFAULT; }
            proc_user_copy(p, a, digest, sizeof(digest), false);
            switch (system_trust_check(digest, b, c)) {
                case TRUST_OK: return 0;
                case TRUST_NO_TIME: return UOS_ENOTIME;
                case TRUST_UNKNOWN: return UOS_ENOENT;
                case TRUST_CERT_TIME: return UOS_ECERTTIME;
            }
            return UOS_ERROR;
        }
        case UOS_SYS_RANDOM: {
            unsigned char sample[UOS_RANDOM_MAX];
            if (!b || b > sizeof(sample)) { return UOS_ERROR; }
            if (!proc_user_range(p, a, (size_t)b, true)) { return UOS_EFAULT; }
            if (proc_entropy_dtb) { (void)platform_rng_prepare(proc_entropy_dtb); }
            bool ok = platform_random_bytes(sample, (size_t)b) == BLOCK_OK;
            if (ok) { proc_user_copy(p, a, sample, (size_t)b, true); }
            crypto_wipe(sample, sizeof(sample));
            return ok ? 0 : UOS_ENORANDOM;
        }
        default: return UOS_ERROR;
    }
}
