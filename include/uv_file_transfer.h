/*
 * Remmina - The GTK+ Remote Desktop Client
 * UltraViewer Protocol Plugin - File Transfer
 *
 * Copyright (C) 2026 hmtheboy154 <buingoc67@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef UV_FILE_TRANSFER_H
#define UV_FILE_TRANSFER_H

#include "uv_types.h"
#include "uv_wire.h"

#define UV_FT_CHUNK_SIZE            32000
#define UV_FT_MAX_ACTIVE_TRANSFERS  16
#define UV_FT_MAX_SESSION_BYTES     ((uint64_t)10ULL * 1024ULL * 1024ULL * 1024ULL)

typedef struct _UvSession UvSession;
typedef struct UvFileTransferManager UvFileTransferManager;

typedef void (*UvFileTransferNoticeCb)(const char *message, gpointer user_data);
typedef void (*UvFileTransferOfferCb)(const char *transfer_id,
                                      const char *file_name,
                                      uint64_t file_size,
                                      gpointer user_data);

typedef struct {
    char id[64];
    char file_name[256];
    char file_path[1024];
    uint64_t file_size;
    uint64_t offset;
    uint64_t reserved_bytes;
    FILE *fp;
    bool is_outbound;
    bool pending;
    bool completed;
    bool cancelled;
} UvFileTransferTask;

UvFileTransferManager *uv_ft_manager_new(UvSession *session, UvFileTransferNoticeCb notice_cb, gpointer callback_data);
void uv_ft_manager_set_offer_cb(UvFileTransferManager *mgr, UvFileTransferOfferCb offer_cb, gpointer offer_data);
void uv_ft_sanitize_filename(const char *raw_name, char *out, size_t out_len);
bool uv_ft_accept_offer(UvFileTransferManager *mgr, const char *transfer_id, const char *dest_path, bool allow_overwrite);
bool uv_ft_reject_offer(UvFileTransferManager *mgr, const char *transfer_id);
bool uv_ft_send_file(UvFileTransferManager *mgr, const char *local_path);
void uv_ft_handle_parts(UvFileTransferManager *mgr, const GArray *parts);
void uv_ft_manager_free(UvFileTransferManager *mgr);

#endif /* UV_FILE_TRANSFER_H */
