/*
 * Remmina - The GTK+ Remote Desktop Client
 * UltraViewer Protocol Plugin - File Transfer Implementation
 *
 * Copyright (C) 2026 hmtheboy154 <buingoc67@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "uv_file_transfer.h"
#include "uv_crypto.h"
#include "uv_session.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <math.h>
#include <errno.h>

struct UvFileTransferManager {
    UvSession *session;
    GList *tasks;
    GMutex mutex;
    UvFileTransferNoticeCb notice_cb;
    gpointer callback_data;
    UvFileTransferOfferCb offer_cb;
    gpointer offer_data;
    uint64_t session_received_bytes;
    uint64_t session_reserved_bytes;
};

static void send_utf16_cmd(UvSession *session, const char *cmd)
{
    uint8_t *utf16 = NULL;
    size_t len = 0;
    if (uv_utf8_to_utf16le(cmd, &utf16, &len)) {
        uv_session_queue_outbound(session, true, utf16, len);
        g_free(utf16);
    }
}

static void send_cancel_cmd(UvSession *session, const char *transfer_id)
{
    char cancel_cmd[128];
    snprintf(cancel_cmd, sizeof(cancel_cmd), "16|||%s", transfer_id);
    send_utf16_cmd(session, cancel_cmd);
}

static bool is_valid_transfer_id(const char *id)
{
    if (!id || !*id) return false;
    size_t len = strlen(id);
    if (len == 0 || len >= 64) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!g_ascii_isalnum(c) && c != '-' && c != '_') {
            return false;
        }
    }
    return true;
}

static bool read_wire_u64(const UvPart *part, uint64_t min_val, uint64_t max_val, uint64_t *out)
{
    if (!part || !part->data || !out) return false;
    if (part->len == 8) {
        double d = uv_read_f64_le(part->data);
        if (!isfinite(d) || d < (double)min_val || d > (double)max_val || trunc(d) != d) {
            return false;
        }
        *out = (uint64_t)d;
        return true;
    }
    if (part->len == 4) {
        uint64_t v = (uint64_t)uv_read_u32_le(part->data);
        if (v < min_val || v > max_val) {
            return false;
        }
        *out = v;
        return true;
    }
    return false;
}

void uv_ft_sanitize_filename(const char *raw_name, char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    if (!raw_name || !*raw_name) {
        g_strlcpy(out, "received_file", out_len);
        return;
    }

    /* Take only the last component across both POSIX '/' and Windows '\' */
    const char *base = raw_name;
    for (const char *p = raw_name; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }

    /* Strip leading dots and whitespace to prevent hidden dotfiles, ".", or ".." */
    while (*base == '.' || *base == ' ' || *base == '\t') {
        base++;
    }

    size_t pos = 0;
    for (const unsigned char *p = (const unsigned char *)base; *p && pos < out_len - 1; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\') {
            out[pos++] = '_';
        } else {
            out[pos++] = (char)c;
        }
    }
    while (pos > 0 && (out[pos - 1] == ' ' || out[pos - 1] == '\t' || out[pos - 1] == '.')) {
        pos--;
    }
    out[pos] = '\0';

    if (pos == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        g_strlcpy(out, "received_file", out_len);
    }
}

static size_t count_active_tasks_locked(UvFileTransferManager *mgr)
{
    size_t count = 0;
    for (GList *l = mgr->tasks; l; l = l->next) {
        UvFileTransferTask *task = (UvFileTransferTask *)l->data;
        if (!task->completed && !task->cancelled) {
            count++;
        }
    }
    return count;
}

static UvFileTransferTask *find_task_locked(UvFileTransferManager *mgr, const char *id)
{
    for (GList *l = mgr->tasks; l; l = l->next) {
        UvFileTransferTask *task = (UvFileTransferTask *)l->data;
        if (strcmp(task->id, id) == 0) {
            return task;
        }
    }
    return NULL;
}

static void release_task_locked(UvFileTransferManager *mgr, UvFileTransferTask *task, bool unlink_partial)
{
    if (!task) return;
    if (task->fp) {
        fclose(task->fp);
        task->fp = NULL;
    }
    if (unlink_partial && !task->is_outbound && !task->completed && task->file_path[0] != '\0') {
        unlink(task->file_path);
    }
    if (task->reserved_bytes > 0) {
        if (mgr->session_reserved_bytes >= task->reserved_bytes) {
            mgr->session_reserved_bytes -= task->reserved_bytes;
        } else {
            mgr->session_reserved_bytes = 0;
        }
        task->reserved_bytes = 0;
    }
    mgr->tasks = g_list_remove(mgr->tasks, task);
    g_free(task);
}

static char *send_next_chunk_locked(UvFileTransferManager *mgr, UvFileTransferTask *task)
{
    if (!task || !task->fp || task->completed || task->cancelled) return NULL;

    uint8_t buf[UV_FT_CHUNK_SIZE];
    fseeko(task->fp, (off_t)task->offset, SEEK_SET);
    size_t n_read = fread(buf, 1, sizeof(buf), task->fp);

    if (n_read == 0) {
        task->completed = true;
        char *msg = g_strdup_printf("File sent successfully: %s", task->file_name);
        release_task_locked(mgr, task, false);
        return msg;
    }

    /* 1-based offset on wire */
    uint64_t wire_offset = task->offset + 1;
    char header[96];
    snprintf(header, sizeof(header), "15|||%s|||%" PRIu64 "|||", task->id, wire_offset);
    size_t hdr_len = strlen(header);

    uint8_t *payload = g_malloc(hdr_len + n_read);
    memcpy(payload, header, hdr_len);
    memcpy(payload + hdr_len, buf, n_read);

    uv_session_queue_outbound(mgr->session, false, payload, hdr_len + n_read);
    g_free(payload);

    task->offset += n_read;
    return NULL;
}

UvFileTransferManager *uv_ft_manager_new(UvSession *session, UvFileTransferNoticeCb notice_cb, gpointer callback_data)
{
    UvFileTransferManager *mgr = g_new0(UvFileTransferManager, 1);
    mgr->session = session;
    mgr->notice_cb = notice_cb;
    mgr->callback_data = callback_data;
    g_mutex_init(&mgr->mutex);
    return mgr;
}

void uv_ft_manager_set_offer_cb(UvFileTransferManager *mgr, UvFileTransferOfferCb offer_cb, gpointer offer_data)
{
    if (!mgr) return;
    g_mutex_lock(&mgr->mutex);
    mgr->offer_cb = offer_cb;
    mgr->offer_data = offer_data;
    g_mutex_unlock(&mgr->mutex);
}

bool uv_ft_send_file(UvFileTransferManager *mgr, const char *local_path)
{
    if (!mgr || !local_path) return false;

    struct stat st;
    if (stat(local_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return false;
    }

    FILE *fp = fopen(local_path, "rb");
    if (!fp) return false;

    char *base = g_path_get_basename(local_path);
    UvFileTransferTask *task = g_new0(UvFileTransferTask, 1);
    snprintf(task->id, sizeof(task->id), "%u", g_random_int_range(10000000, 99999999));
    uv_ft_sanitize_filename(base, task->file_name, sizeof(task->file_name));
    g_strlcpy(task->file_path, local_path, sizeof(task->file_path));
    task->file_size = (uint64_t)st.st_size;
    task->offset = 0;
    task->fp = fp;
    task->is_outbound = true;
    g_free(base);

    g_mutex_lock(&mgr->mutex);
    if (count_active_tasks_locked(mgr) >= UV_FT_MAX_ACTIVE_TRANSFERS) {
        g_mutex_unlock(&mgr->mutex);
        fclose(fp);
        g_free(task);
        return false;
    }
    mgr->tasks = g_list_append(mgr->tasks, task);
    char offer_cmd[512];
    snprintf(offer_cmd, sizeof(offer_cmd), "13|||%s|||%s|||%" PRIu64, task->id, task->file_name, task->file_size);
    char *notice = g_strdup_printf("Offering file to partner: %s (%" PRIu64 " bytes)", task->file_name, task->file_size);
    UvFileTransferNoticeCb notice_cb = mgr->notice_cb;
    gpointer cb_data = mgr->callback_data;
    g_mutex_unlock(&mgr->mutex);

    send_utf16_cmd(mgr->session, offer_cmd);

    if (notice_cb) {
        notice_cb(notice, cb_data);
    }
    g_free(notice);
    return true;
}

bool uv_ft_accept_offer(UvFileTransferManager *mgr, const char *transfer_id, const char *dest_path, bool allow_overwrite)
{
    if (!mgr || !is_valid_transfer_id(transfer_id) || !dest_path || !*dest_path) {
        return false;
    }

    char *notice = NULL;
    UvFileTransferNoticeCb notice_cb = NULL;
    gpointer cb_data = NULL;
    bool accepted = false;

    g_mutex_lock(&mgr->mutex);
    notice_cb = mgr->notice_cb;
    cb_data = mgr->callback_data;

    UvFileTransferTask *task = find_task_locked(mgr, transfer_id);
    if (!task || task->is_outbound || !task->pending || task->cancelled || task->completed || task->fp) {
        g_mutex_unlock(&mgr->mutex);
        return false;
    }

    int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | (allow_overwrite ? O_TRUNC : O_EXCL);
    int fd = open(dest_path, flags, 0600);
    if (fd < 0) {
        notice = g_strdup_printf("Failed to create file '%s' (%s); transfer rejected.",
                                 dest_path, g_strerror(errno));
        send_cancel_cmd(mgr->session, task->id);
        release_task_locked(mgr, task, false);
        g_mutex_unlock(&mgr->mutex);
        if (notice_cb && notice) notice_cb(notice, cb_data);
        g_free(notice);
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        notice = g_strdup_printf("Refused non-regular destination '%s'; transfer rejected.", dest_path);
        send_cancel_cmd(mgr->session, task->id);
        release_task_locked(mgr, task, false);
        g_mutex_unlock(&mgr->mutex);
        if (notice_cb && notice) notice_cb(notice, cb_data);
        g_free(notice);
        return false;
    }

    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        close(fd);
        send_cancel_cmd(mgr->session, task->id);
        release_task_locked(mgr, task, false);
        g_mutex_unlock(&mgr->mutex);
        return false;
    }

    g_strlcpy(task->file_path, dest_path, sizeof(task->file_path));
    task->pending = false;
    task->fp = fp;

    /* Accept offer: 14|||<id>|||1 */
    char accept_cmd[128];
    snprintf(accept_cmd, sizeof(accept_cmd), "14|||%s|||1", task->id);
    send_utf16_cmd(mgr->session, accept_cmd);

    if (task->file_size == 0) {
        task->completed = true;
        notice = g_strdup_printf("Received file saved to: %s", task->file_path);
        release_task_locked(mgr, task, false);
    } else {
        notice = g_strdup_printf("Receiving file from partner: %s (%" PRIu64 " bytes)",
                                 task->file_name, task->file_size);
    }
    accepted = true;
    g_mutex_unlock(&mgr->mutex);

    if (notice_cb && notice) {
        notice_cb(notice, cb_data);
    }
    g_free(notice);
    return accepted;
}

bool uv_ft_reject_offer(UvFileTransferManager *mgr, const char *transfer_id)
{
    if (!mgr || !is_valid_transfer_id(transfer_id)) {
        return false;
    }

    char *notice = NULL;
    UvFileTransferNoticeCb notice_cb = NULL;
    gpointer cb_data = NULL;
    bool found = false;

    g_mutex_lock(&mgr->mutex);
    notice_cb = mgr->notice_cb;
    cb_data = mgr->callback_data;

    UvFileTransferTask *task = find_task_locked(mgr, transfer_id);
    if (task && !task->is_outbound && !task->completed) {
        notice = g_strdup_printf("Declined incoming file: %s", task->file_name);
        send_cancel_cmd(mgr->session, task->id);
        task->cancelled = true;
        release_task_locked(mgr, task, true);
        found = true;
    }
    g_mutex_unlock(&mgr->mutex);

    if (notice_cb && notice) {
        notice_cb(notice, cb_data);
    }
    g_free(notice);
    return found;
}

void uv_ft_handle_parts(UvFileTransferManager *mgr, const GArray *parts)
{
    if (!mgr || !parts || parts->len < 2) return;

    const UvPart *p0 = &g_array_index(parts, UvPart, 0);
    if (p0->len < 1) return;
    uint8_t cmd = p0->data[0];

    const UvPart *p1 = &g_array_index(parts, UvPart, 1);
    char id[64];
    size_t id_len = p1->len < sizeof(id) - 1 ? p1->len : sizeof(id) - 1;
    memcpy(id, p1->data, id_len);
    id[id_len] = '\0';

    if (!is_valid_transfer_id(id)) {
        return;
    }

    char *notice = NULL;
    UvFileTransferNoticeCb notice_cb = NULL;
    gpointer notice_data = NULL;
    UvFileTransferOfferCb offer_cb = NULL;
    gpointer offer_data = NULL;
    char offer_name[256] = { 0 };
    uint64_t offer_size = 0;

    g_mutex_lock(&mgr->mutex);
    notice_cb = mgr->notice_cb;
    notice_data = mgr->callback_data;

    switch (cmd) {
    case 13: { /* Incoming Offer from host: require explicit user confirmation */
        if (parts->len < 4) break;
        const UvPart *p2 = &g_array_index(parts, UvPart, 2);
        const UvPart *p3 = &g_array_index(parts, UvPart, 3);

        char raw_name[256];
        size_t name_len = p2->len < sizeof(raw_name) - 1 ? p2->len : sizeof(raw_name) - 1;
        memcpy(raw_name, p2->data, name_len);
        raw_name[name_len] = '\0';

        char clean_name[256];
        uv_ft_sanitize_filename(raw_name, clean_name, sizeof(clean_name));

        uint64_t file_size = 0;
        if (!read_wire_u64(p3, 0, UV_FT_MAX_SESSION_BYTES, &file_size)) {
            send_cancel_cmd(mgr->session, id);
            notice = g_strdup_printf("Rejected incoming file offer with invalid size: %s", clean_name);
            break;
        }

        if (find_task_locked(mgr, id) != NULL) {
            break;
        }

        uint64_t total_committed = mgr->session_received_bytes + mgr->session_reserved_bytes;
        if (count_active_tasks_locked(mgr) >= UV_FT_MAX_ACTIVE_TRANSFERS ||
            total_committed > UV_FT_MAX_SESSION_BYTES ||
            file_size > UV_FT_MAX_SESSION_BYTES - total_committed) {
            send_cancel_cmd(mgr->session, id);
            notice = g_strdup_printf("Rejected incoming file offer (session transfer limit reached): %s",
                                     clean_name);
            break;
        }

        /* Fail closed when no user-confirmation callback is installed */
        if (!mgr->offer_cb) {
            send_cancel_cmd(mgr->session, id);
            notice = g_strdup_printf("Rejected incoming file offer (confirmation required): %s",
                                     clean_name);
            break;
        }

        UvFileTransferTask *task = g_new0(UvFileTransferTask, 1);
        g_strlcpy(task->id, id, sizeof(task->id));
        g_strlcpy(task->file_name, clean_name, sizeof(task->file_name));
        task->file_size = file_size;
        task->offset = 0;
        task->reserved_bytes = file_size;
        task->fp = NULL;
        task->is_outbound = false;
        task->pending = true;
        mgr->tasks = g_list_append(mgr->tasks, task);
        mgr->session_reserved_bytes += file_size;

        offer_cb = mgr->offer_cb;
        offer_data = mgr->offer_data;
        g_strlcpy(offer_name, clean_name, sizeof(offer_name));
        offer_size = file_size;
        break;
    }
    case 14: { /* Accept from host (for our outbound offer) */
        UvFileTransferTask *task = find_task_locked(mgr, id);
        if (task && task->is_outbound) {
            notice = send_next_chunk_locked(mgr, task);
        }
        break;
    }
    case 15: { /* Chunk from host */
        if (parts->len < 4) break;
        const UvPart *p2 = &g_array_index(parts, UvPart, 2);
        const UvPart *p3 = &g_array_index(parts, UvPart, 3);

        UvFileTransferTask *task = find_task_locked(mgr, id);
        if (!task || task->is_outbound || task->pending || task->cancelled || task->completed || !task->fp) {
            break;
        }

        uint64_t offset_1_based = 0;
        if (!read_wire_u64(p2, 1, UV_FT_MAX_SESSION_BYTES + 1, &offset_1_based) ||
            p3->len > UV_FT_CHUNK_SIZE ||
            (offset_1_based - 1) != task->offset ||
            (uint64_t)p3->len > task->file_size - task->offset) {
            notice = g_strdup_printf("Aborted incoming file transfer '%s': unexpected chunk offset or size",
                                     task->file_name);
            send_cancel_cmd(mgr->session, task->id);
            task->cancelled = true;
            release_task_locked(mgr, task, true);
            break;
        }

        if (p3->len > 0) {
            if (fwrite(p3->data, 1, p3->len, task->fp) != p3->len) {
                notice = g_strdup_printf("Aborted incoming file transfer '%s': disk write failed",
                                         task->file_name);
                send_cancel_cmd(mgr->session, task->id);
                task->cancelled = true;
                release_task_locked(mgr, task, true);
                break;
            }
            task->offset += p3->len;
            mgr->session_received_bytes += p3->len;
            if (task->reserved_bytes >= p3->len) {
                task->reserved_bytes -= p3->len;
                if (mgr->session_reserved_bytes >= p3->len) {
                    mgr->session_reserved_bytes -= p3->len;
                } else {
                    mgr->session_reserved_bytes = 0;
                }
            }
        }

        /* Send Ack: 21|||<id> */
        char ack_cmd[128];
        snprintf(ack_cmd, sizeof(ack_cmd), "21|||%s", task->id);
        send_utf16_cmd(mgr->session, ack_cmd);

        if (task->offset >= task->file_size) {
            task->completed = true;
            notice = g_strdup_printf("Received file saved to: %s", task->file_path);
            release_task_locked(mgr, task, false);
        }
        break;
    }
    case 21: { /* Ack from host */
        UvFileTransferTask *task = find_task_locked(mgr, id);
        if (task && task->is_outbound) {
            notice = send_next_chunk_locked(mgr, task);
        }
        break;
    }
    case 16: { /* Cancel from host */
        UvFileTransferTask *task = find_task_locked(mgr, id);
        if (task) {
            notice = g_strdup_printf("File transfer cancelled: %s", task->file_name);
            task->cancelled = true;
            release_task_locked(mgr, task, true);
        }
        break;
    }
    default:
        break;
    }

    g_mutex_unlock(&mgr->mutex);

    if (notice_cb && notice) {
        notice_cb(notice, notice_data);
    }
    g_free(notice);

    if (offer_cb) {
        offer_cb(id, offer_name, offer_size, offer_data);
    }
}

void uv_ft_manager_free(UvFileTransferManager *mgr)
{
    if (!mgr) return;

    g_mutex_lock(&mgr->mutex);
    while (mgr->tasks) {
        UvFileTransferTask *task = (UvFileTransferTask *)mgr->tasks->data;
        release_task_locked(mgr, task, true);
    }
    g_mutex_unlock(&mgr->mutex);

    g_mutex_clear(&mgr->mutex);
    g_free(mgr);
}
