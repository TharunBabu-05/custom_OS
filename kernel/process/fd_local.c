#include "process_internal.h"

int64_t proc_local_name_call(struct process *p, uint64_t token, uint64_t address, uint64_t bytes, bool bind)
{
    char name[UOS_LOCAL_NAME_MAX + 1];
    if (!bytes || bytes > UOS_LOCAL_NAME_MAX) { return UOS_ERROR; }
    if (!proc_user_range(p, address, (size_t)bytes, false)) { return UOS_EFAULT; }
    proc_user_copy(p, address, name, (size_t)bytes, false);
    for (unsigned i = 0; i < bytes; ++i) {
        if (!name[i]) { return UOS_ERROR; }
    }
    name[bytes] = 0;
    return bind ? local_socket_bind(token, name) : local_socket_connect(token, name);
}

static void discard_control(struct local_control *local)
{
    struct descriptor_control *control = (struct descriptor_control *)local;
    for (unsigned i = 0; i < control->count; ++i) {
        struct numbered_fd fd = control->entries[i].fd;
        if (fd.kind == FD_FILE) { (void)kfile_close(LOCAL_FILE_ESCROW, fd.token); }
        if (fd.object) { proc_fd_reference_put(fd.object); }
    }
    (void)kfree(control);
}

int64_t process_send_file(uint64_t socket, struct local_packet *reply, uint64_t owner, uint64_t file)
{
    struct descriptor_control *control = kcalloc(1, sizeof(*control));
    if (!control) { return UOS_ENOMEM; }
    control->local.dispose = discard_control;
    uint64_t token;
    enum fs_result result = kfile_dup_to(owner, file, LOCAL_FILE_ESCROW, KFILE_READ, 0, &token);
    if (result != FS_OK) {
        discard_control(&control->local);
        return proc_numbered_error(result);
    }
    control->count = 1;
    control->local.files = 1;
    control->entries[0].fd = (struct numbered_fd){.kind = FD_FILE, .flags = UOS_CLOEXEC, .token = token};
    control->entries[0].rights = UOS_READ;
    struct local_packet packet = *reply;
    packet.control = &control->local;
    int64_t sent = local_socket_send(socket, &packet);
    if (sent < 0) { discard_control(&control->local); }
    return sent;
}

static int64_t export_descriptor(struct process *p, struct descriptor_control *control, struct uos_local_right input)
{
    if (input.fd < 0 || input.fd >= UOS_NUMBERED_FD_MAX) { return UOS_EBADF; }
    struct numbered_fd fd = p->numbered[nospec_index((uint64_t)input.fd, UOS_NUMBERED_FD_MAX)];
    uint64_t owner, file = proc_descriptor_file(p, fd, &owner);
    unsigned rights = input.rights;
    if (file) {
        struct kfile_status status;
        if (kfile_stat(owner, file, &status) != FS_OK) { return UOS_EBADF; }
        unsigned permitted = status.flags & (KFILE_READ | KFILE_WRITE);
        if (!rights) { rights = permitted; }
        if (!rights || (rights & ~permitted) || !proc_can_pass_file(p, rights)) { return UOS_EACCES; }
        fd = (struct numbered_fd){.kind = FD_FILE};
        enum fs_result result = kfile_dup_to(owner, file, LOCAL_FILE_ESCROW, rights, 0, &fd.token);
        if (result != FS_OK) { return proc_numbered_error(result); }
        ++control->local.files;
    } else {
        if (!fd.object && fd.kind != FD_LOCAL) { return UOS_EBADF; }
        if (rights) { return UOS_ERROR; }
        if (!(p->permissions & UOS_ALLOW_FD_PASS)) { return UOS_EACCES; }
        if (fd.object && !proc_fd_reference_get(fd.object)) { return UOS_ENOSPC; }
        if (fd.kind == FD_LOCAL) { control->local.sockets[control->local.targets++] = fd.token; }
    }
    fd.flags |= UOS_CLOEXEC;
    control->entries[control->count].fd = fd;
    control->entries[control->count++].rights = rights;
    return 0;
}

int64_t proc_local_sendmsg(struct process *p, uint64_t token, const struct uos_local_msgvec *vec)
{
    const struct uos_local_message *msg = &vec->message;
    if (msg->flags || msg->name[UOS_LOCAL_NAME_MAX]) { return UOS_ERROR; }
    if (msg->bytes > UOS_LOCAL_MSG_MAX) { return UOS_EMSGSIZE; }
    if (!proc_user_range(p, msg->data, msg->bytes, false)) { return UOS_EFAULT; }
    unsigned char bytes[UOS_LOCAL_MSG_MAX];
    proc_user_copy(p, msg->data, bytes, msg->bytes, false);
    struct local_packet packet = {
        .data = bytes,
        .name = msg->name,
        .bytes = msg->bytes,
        .desktop_clipboard = proc_desktop_session && process_desktop_client(p->owner)};
    if (vec->count) {
        struct descriptor_control *control = kcalloc(1, sizeof(*control));
        if (!control) { return UOS_ENOMEM; }
        control->local.dispose = discard_control;
        for (unsigned i = 0; i < vec->count; ++i) {
            int64_t result = export_descriptor(p, control, vec->entries[i]);
            if (result) {
                discard_control(&control->local);
                return result;
            }
        }
        packet.control = &control->local;
    }
    int64_t result = local_socket_send(token, &packet);
    if (result < 0 && packet.control) { discard_control(packet.control); }
    return result;
}

static int64_t import_control(struct process *p, struct descriptor_control *control, struct uos_local_msgvec *vec)
{
    unsigned count = control ? control->count : 0;
    unsigned wanted = count;
    unsigned slots[UOS_LOCAL_RIGHTS_MAX], available = 0;
    bool discard = (vec->message.flags & UOS_MSG_DISCARD_RIGHTS) != 0;
    bool inherit = (vec->message.flags & UOS_MSG_INHERIT_RIGHTS) != 0;
    if (!discard && count > vec->count) { return UOS_ENOSPC; }
    if (count > vec->count) { count = vec->count; }
    unsigned room = proc_descriptor_room(p);
    if (!discard && count > room) { return UOS_ENOSPC; }
    if (count > room) { count = room; }
    for (unsigned i = 0; i < UOS_NUMBERED_FD_MAX && available < count; ++i) {
        if (!p->numbered[i].kind) { slots[available++] = i; }
    }
    if (!discard && available < count) { return UOS_ENOSPC; }
    count = available;
    for (unsigned i = 0; i < count; ++i) {
        unsigned kind = control->entries[i].fd.kind;
        if ((proc_numbered_socket(kind) && !(p->permissions & UOS_ALLOW_NETWORK)) ||
            (kind == FD_FILE && (control->entries[i].rights & UOS_WRITE) && !(p->permissions & UOS_ALLOW_FILE_WRITE))) {
            return UOS_EACCES;
        }
    }
    uint64_t owner = proc_numbered_owner(p->owner);
    unsigned prepared = 0;
    for (; prepared < count; ++prepared) {
        struct numbered_fd fd = control->entries[prepared].fd;
        if ((fd.kind == FD_FILE && kfile_receive(LOCAL_FILE_ESCROW, fd.token, owner) != FS_OK) ||
            (fd.kind == FD_LOCAL && !local_socket_retain(fd.token))) {
            break;
        }
    }
    if (prepared != count) {
        while (prepared) {
            struct numbered_fd fd = control->entries[--prepared].fd;
            if (fd.kind == FD_FILE) { (void)kfile_receive(owner, fd.token, LOCAL_FILE_ESCROW); }
            if (fd.kind == FD_LOCAL) { local_socket_close(fd.token); }
        }
        return UOS_EBADF;
    }
    vec->count = count;
    vec->message.flags = count < wanted ? UOS_MSG_CTRUNC : 0;
    for (unsigned i = 0; i < count; ++i) {
        p->numbered[slots[i]] = control->entries[i].fd;
        if (inherit) { p->numbered[slots[i]].flags = (p->numbered[slots[i]].flags & ~UOS_CLOEXEC) | NUMBERED_INHERIT; }
        vec->entries[i] = (struct uos_local_right){(int32_t)slots[i], control->entries[i].rights};
        control->entries[i].fd = (struct numbered_fd){0};
    }
    return 0;
}

int64_t
proc_local_recvmsg(struct process *p, uint64_t token, uint64_t address, struct uos_local_msgvec *vec, bool vector)
{
    struct uos_local_message *msg = &vec->message;
    if ((msg->flags & ~(vector ? UOS_MSG_DISCARD_RIGHTS | UOS_MSG_INHERIT_RIGHTS : 0u)) ||
        msg->bytes > UOS_LOCAL_MSG_MAX) {
        return UOS_ERROR;
    }
    struct local_packet packet;
    int64_t result = local_socket_peek(token, &packet);
    if (result <= 0) { return result; }
    unsigned bytes = msg->bytes < packet.bytes ? msg->bytes : packet.bytes;
    if (!bytes && packet.bytes && !packet.datagram) { return UOS_EMSGSIZE; }
    if (!proc_user_range(p, msg->data, bytes, true)) { return UOS_EFAULT; }
    result = import_control(p, (struct descriptor_control *)packet.control, vec);
    if (result) { return result; }
    msg->fd = !vector && vec->count ? vec->entries[0].fd : -1;
    msg->rights = !vector && vec->count ? vec->entries[0].rights : 0;
    msg->bytes = bytes;
    if (packet.datagram && bytes < packet.bytes) { msg->flags |= UOS_MSG_TRUNC; }
    proc_copy(msg->name, packet.name, sizeof(msg->name));
    proc_user_copy(p, msg->data, (void *)packet.data, bytes, true);
    proc_user_copy(p, address, vec, vector ? sizeof(*vec) : sizeof(*msg), true);
    local_socket_consume(token, bytes);
    return bytes;
}
