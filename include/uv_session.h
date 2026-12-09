/*
 * Remmina - The GTK+ Remote Desktop Client
 * UltraViewer Protocol Plugin - Session State Machine & Worker
 *
 * Copyright (C) 2026 hmtheboy154 <buingoc67@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef UV_SESSION_H
#define UV_SESSION_H

#include "uv_types.h"
#include "uv_tls.h"
#include "uv_command.h"
#include "uv_screen.h"
#include "uv_cursor.h"
#include "uv_clipboard.h"
#include "uv_input.h"
#include "uv_audio.h"
#include "uv_file_transfer.h"

typedef struct _UvSession UvSession;

typedef void (*UvSessionConnectedCb)(UvSession *session, int width, int height, gpointer user_data);
typedef void (*UvSessionFrameReadyCb)(UvSession *session, gpointer user_data);
typedef void (*UvSessionCursorChangeCb)(UvSession *session, GdkCursor *cursor, gpointer user_data);
typedef void (*UvSessionCursorPositionCb)(UvSession *session, int16_t x, int16_t y, gpointer user_data);
typedef void (*UvSessionClipboardCb)(UvSession *session, const char *text, gpointer user_data);
typedef void (*UvSessionChatCb)(UvSession *session, const char *text, gpointer user_data);
typedef void (*UvSessionClosedCb)(UvSession *session, const char *error_msg, gpointer user_data);
typedef bool (*UvSessionAuthRequestCb)(UvSession *session, char **out_new_password, gpointer user_data);
typedef bool (*UvSessionCaptchaRequestCb)(UvSession *session, const UvCaptchaChallenge *challenge,
                                          char **out_token, gpointer user_data);
typedef void (*UvSessionFileOfferCb)(UvSession *session, const char *transfer_id,
                                     const char *file_name, uint64_t file_size,
                                     gpointer user_data);

struct _UvSession {
    /* Credentials & Connection Params */
    char partner_id[32];
    char partner_password[64];
    char display_name[32];
    char custom_dict_path[256];
    int quality_preset;
    bool insecure_tls;

    /* State */
    volatile bool running;
    volatile bool connected;
    int wake_pipe[2];
    GThread *worker_thread;

    /* Sockets */
    UvTlsSocket *cmd_sock;
    UvTlsSocket *relay_sock;

    /* Identities */
    UvClientIdentity client_ident;
    UvPartnerLookup partner_lookup;
    char connection_hash[17];

    /* Captcha token from UltraViewer's verification page, kept for this run
     * and carried by every registration until the session ends. */
    char captcha_token[UV_CAPTCHA_TOKEN_MAX + 1];

    /* Subsystems */
    GMutex renderer_mutex;
    UvScreenRenderer *renderer;
    volatile bool pending_screen_refresh;
    UvCursorManager *cursor_mgr;
    bool show_cursor;
    UvAudio *audio;
    bool sound_enabled;
    UvFileTransferManager *ft_mgr;

    /* Outgoing Queue & Mouse Coalescing */
    GAsyncQueue *outbound_queue;
    GByteArray *tx_batch;
    uint8_t partner_ip_rev[4];
    bool has_partner_ip_rev;

    GMutex input_mutex;
    bool pending_mouse_move;
    int pending_mouse_x;
    int pending_mouse_y;
    uint16_t pending_mouse_flags;
    bool has_last_sent_mouse;
    int last_sent_mouse_x;
    int last_sent_mouse_y;
    uint16_t last_sent_mouse_flags;
    gint64 last_mouse_send_time;

    /* Timers */
    gint64 last_relay_ping_time;
    gint64 last_peer_heartbeat_time;
    gint64 last_cmd_keepalive_time;

    /* Callbacks */
    UvSessionConnectedCb on_connected;
    UvSessionFrameReadyCb on_frame_ready;
    UvSessionCursorChangeCb on_cursor_change;
    UvSessionCursorPositionCb on_cursor_position;
    UvSessionClipboardCb on_clipboard_received;
    UvSessionChatCb on_chat_received;
    UvSessionClosedCb on_closed;
    UvSessionAuthRequestCb on_auth_request;
    UvSessionCaptchaRequestCb on_captcha_request;
    UvSessionFileOfferCb on_file_offer;
    gpointer callback_data;
};

UvSession *uv_session_new(const char *partner_id,
                          const char *partner_password,
                          const char *display_name,
                          const char *dict_path,
                          int quality_preset,
                          bool insecure_tls,
                          gpointer user_data);

void uv_session_free(UvSession *session);

bool uv_session_start(UvSession *session);

void uv_session_stop(UvSession *session);

void uv_session_captcha_keepalive(gpointer user_data);

void uv_session_queue_outbound(UvSession *session, bool format_flag, const uint8_t *payload, size_t len);

void uv_session_queue_mouse_move(UvSession *session, int x, int y, uint16_t flags);

void uv_session_flush_mouse_move(UvSession *session);

void uv_session_send_chat(UvSession *session, const char *text);

void uv_session_send_clipboard(UvSession *session, const char *text);

void uv_session_send_action(UvSession *session, const char *action_code);

void uv_session_toggle_sound(UvSession *session, bool enabled);

bool uv_session_send_file(UvSession *session, const char *local_path);

bool uv_session_accept_file_offer(UvSession *session, const char *transfer_id,
                                  const char *dest_path, bool allow_overwrite);

bool uv_session_reject_file_offer(UvSession *session, const char *transfer_id);

bool uv_session_refresh_screen(UvSession *session);

bool uv_session_sync_display_surface(UvSession *session, cairo_surface_t **display_surface,
                                     int *out_x, int *out_y, int *out_w, int *out_h);

#endif /* UV_SESSION_H */
