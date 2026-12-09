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

#include "uv_session.h"
#include "uv_wire.h"
#include "uv_crypto.h"
#include <unistd.h>
#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <arpa/inet.h>

#define UV_MOUSE_COALESCE_INTERVAL_US 8000 /* 125 Hz max mouse move rate */

typedef struct {
    bool format_flag;
    uint8_t *payload;
    size_t len;
} OutboundMsg;

static void free_outbound_msg(gpointer data)
{
    if (data) {
        OutboundMsg *m = (OutboundMsg *)data;
        g_free(m->payload);
        g_free(m);
    }
}

static void uv_session_on_file_transfer_notice(const char *message, gpointer user_data)
{
    UvSession *session = (UvSession *)user_data;
    if (session && session->on_chat_received && message) {
        char *formatted = g_strdup_printf("[File Transfer] %s", message);
        session->on_chat_received(session, formatted, session->callback_data);
        g_free(formatted);
    }
}

static void uv_session_on_file_offer(const char *transfer_id, const char *file_name,
                                     uint64_t file_size, gpointer user_data)
{
    UvSession *session = (UvSession *)user_data;
    if (session && session->on_file_offer) {
        session->on_file_offer(session, transfer_id, file_name, file_size, session->callback_data);
    } else if (session && session->ft_mgr) {
        uv_ft_reject_offer(session->ft_mgr, transfer_id);
    }
}

UvSession *uv_session_new(const char *partner_id,
                          const char *partner_password,
                          const char *display_name,
                          const char *dict_path,
                          int quality_preset,
                          bool insecure_tls,
                          gpointer user_data)
{
    UvSession *session = g_new0(UvSession, 1);
    g_strlcpy(session->partner_id, partner_id ? partner_id : "", sizeof(session->partner_id));
    g_strlcpy(session->partner_password, partner_password ? partner_password : "", sizeof(session->partner_password));

    char default_name[64];
    if (display_name && *display_name && strcmp(display_name, "Remmina") != 0) {
        g_strlcpy(default_name, display_name, sizeof(default_name));
    } else {
        const char *host = g_get_host_name();
        if (host && *host) {
            snprintf(default_name, sizeof(default_name), "Remmina - %s", host);
        } else {
            snprintf(default_name, sizeof(default_name), "Remmina");
        }
    }
    g_strlcpy(session->display_name, default_name, sizeof(session->display_name));
    g_strlcpy(session->custom_dict_path, dict_path ? dict_path : "", sizeof(session->custom_dict_path));
    session->quality_preset = quality_preset > 0 ? quality_preset : 45;
    session->insecure_tls = insecure_tls;
    session->callback_data = user_data;

    session->outbound_queue = g_async_queue_new_full(free_outbound_msg);
    session->tx_batch = g_byte_array_sized_new(4096);
    g_mutex_init(&session->input_mutex);
    g_mutex_init(&session->renderer_mutex);
    session->cursor_mgr = uv_cursor_manager_new();
    session->audio = uv_audio_new();
    session->sound_enabled = true;
    session->ft_mgr = uv_ft_manager_new(session, uv_session_on_file_transfer_notice, session);
    uv_ft_manager_set_offer_cb(session->ft_mgr, uv_session_on_file_offer, session);

    if (pipe(session->wake_pipe) == 0) {
        int flags0 = fcntl(session->wake_pipe[0], F_GETFL, 0);
        if (flags0 >= 0) fcntl(session->wake_pipe[0], F_SETFL, flags0 | O_NONBLOCK);
        int flags1 = fcntl(session->wake_pipe[1], F_GETFL, 0);
        if (flags1 >= 0) fcntl(session->wake_pipe[1], F_SETFL, flags1 | O_NONBLOCK);
    } else {
        session->wake_pipe[0] = -1;
        session->wake_pipe[1] = -1;
    }

    return session;
}

void uv_session_free(UvSession *session)
{
    if (!session) return;

    uv_session_stop(session);

    g_mutex_lock(&session->renderer_mutex);
    if (session->renderer) {
        uv_screen_renderer_free(session->renderer);
        session->renderer = NULL;
    }
    g_mutex_unlock(&session->renderer_mutex);
    g_mutex_clear(&session->renderer_mutex);
    if (session->ft_mgr) {
        uv_ft_manager_free(session->ft_mgr);
        session->ft_mgr = NULL;
    }
    if (session->audio) {
        uv_audio_free(session->audio);
        session->audio = NULL;
    }
    if (session->cursor_mgr) {
        uv_cursor_manager_free(session->cursor_mgr);
        session->cursor_mgr = NULL;
    }
    if (session->outbound_queue) {
        g_async_queue_unref(session->outbound_queue);
        session->outbound_queue = NULL;
    }
    if (session->tx_batch) {
        g_byte_array_unref(session->tx_batch);
        session->tx_batch = NULL;
    }
    g_mutex_clear(&session->input_mutex);
    if (session->wake_pipe[0] >= 0) {
        close(session->wake_pipe[0]);
        close(session->wake_pipe[1]);
        session->wake_pipe[0] = -1;
        session->wake_pipe[1] = -1;
    }

    g_free(session);
}

static void wake_worker(UvSession *session)
{
    if (session->wake_pipe[1] >= 0) {
        uint8_t b = 1;
        if (write(session->wake_pipe[1], &b, 1) < 0) {
            /* ignore */
        }
    }
}

void uv_session_queue_outbound(UvSession *session, bool format_flag, const uint8_t *payload, size_t len)
{
    if (!session || !session->running || !payload || len == 0) return;

    OutboundMsg *msg = g_new0(OutboundMsg, 1);
    msg->format_flag = format_flag;
    msg->payload = g_memdup2(payload, len);
    msg->len = len;

    g_async_queue_push(session->outbound_queue, msg);
    wake_worker(session);
}

void uv_session_queue_mouse_move(UvSession *session, int x, int y, uint16_t flags)
{
    if (!session || !session->running) return;

    bool should_wake = false;
    g_mutex_lock(&session->input_mutex);
    if (!session->pending_mouse_move &&
        session->has_last_sent_mouse &&
        session->last_sent_mouse_x == x &&
        session->last_sent_mouse_y == y &&
        session->last_sent_mouse_flags == flags) {
        g_mutex_unlock(&session->input_mutex);
        return;
    }
    if (!session->pending_mouse_move) {
        should_wake = true;
    }
    session->pending_mouse_move = true;
    session->pending_mouse_x = x;
    session->pending_mouse_y = y;
    session->pending_mouse_flags = flags;
    g_mutex_unlock(&session->input_mutex);

    if (should_wake) {
        wake_worker(session);
    }
}

void uv_session_flush_mouse_move(UvSession *session)
{
    if (!session || !session->running) return;

    bool have_move = false;
    int x = 0, y = 0;
    uint16_t flags = 0;

    g_mutex_lock(&session->input_mutex);
    if (session->pending_mouse_move) {
        have_move = true;
        x = session->pending_mouse_x;
        y = session->pending_mouse_y;
        flags = session->pending_mouse_flags;
        session->pending_mouse_move = false;
        session->has_last_sent_mouse = true;
        session->last_sent_mouse_x = x;
        session->last_sent_mouse_y = y;
        session->last_sent_mouse_flags = flags;
        session->last_mouse_send_time = g_get_monotonic_time();
    }
    g_mutex_unlock(&session->input_mutex);

    if (have_move) {
        char move_str[96];
        int len = snprintf(move_str, sizeof(move_str), "8|||512|||%u|||%d|||%d",
                           (unsigned int)flags, x, y);
        if (len > 0) {
            uv_session_queue_outbound(session, false, (const uint8_t *)move_str, (size_t)len);
        }
    }
}

void uv_session_send_chat(UvSession *session, const char *text)
{
    if (!session || !text || !*text) return;

    char *msg_str = g_strdup_printf("12|||%s", text);
    uint8_t *utf16 = NULL;
    size_t utf16_len = 0;
    if (uv_utf8_to_utf16le(msg_str, &utf16, &utf16_len)) {
        uv_session_queue_outbound(session, true, utf16, utf16_len);
        g_free(utf16);
    }
    g_free(msg_str);
}

void uv_session_send_clipboard(UvSession *session, const char *text)
{
    if (!session || !text) return;

    uint8_t *payload = NULL;
    size_t len = 0;
    bool format_flag = false;
    if (uv_clipboard_encode_viewer_to_host(text, &payload, &len, &format_flag)) {
        uv_session_queue_outbound(session, format_flag, payload, len);
        g_free(payload);
    }
}

void uv_session_send_action(UvSession *session, const char *action_code)
{
    if (!session || !action_code) return;

    uint8_t *utf16 = NULL;
    size_t utf16_len = 0;
    if (uv_utf8_to_utf16le(action_code, &utf16, &utf16_len)) {
        uv_session_queue_outbound(session, true, utf16, utf16_len);
        g_free(utf16);
    }
}

void uv_session_toggle_sound(UvSession *session, bool enabled)
{
    if (!session) return;
    session->sound_enabled = enabled;
    if (!enabled && session->audio) {
        uv_audio_clear_queue(session->audio);
    }
    const char *req = enabled ? "46|||-1" : "46|||0";
    uint8_t *utf16 = NULL;
    size_t len = 0;
    if (uv_utf8_to_utf16le(req, &utf16, &len)) {
        uv_session_queue_outbound(session, true, utf16, len);
        g_free(utf16);
    }
}

bool uv_session_send_file(UvSession *session, const char *local_path)
{
    if (!session || !session->ft_mgr || !local_path) return false;
    return uv_ft_send_file(session->ft_mgr, local_path);
}

bool uv_session_accept_file_offer(UvSession *session, const char *transfer_id,
                                  const char *dest_path, bool allow_overwrite)
{
    if (!session || !session->ft_mgr) return false;
    return uv_ft_accept_offer(session->ft_mgr, transfer_id, dest_path, allow_overwrite);
}

bool uv_session_reject_file_offer(UvSession *session, const char *transfer_id)
{
    if (!session || !session->ft_mgr) return false;
    return uv_ft_reject_offer(session->ft_mgr, transfer_id);
}

bool uv_session_refresh_screen(UvSession *session)
{
    if (!session || !session->running) return false;

    session->pending_screen_refresh = true;
    char *login_msg = uv_create_login_message(&session->client_ident,
                                              &session->partner_lookup,
                                              session->partner_password,
                                              session->display_name,
                                              0,
                                              session->quality_preset,
                                              session->connection_hash);
    if (!login_msg) return false;

    uv_session_queue_outbound(session, false, (const uint8_t *)login_msg, strlen(login_msg));
    g_free(login_msg);
    return true;
}

bool uv_session_sync_display_surface(UvSession *session, cairo_surface_t **display_surface,
                                     int *out_x, int *out_y, int *out_w, int *out_h)
{
    if (!session || !display_surface) return false;
    g_mutex_lock(&session->renderer_mutex);
    bool updated = false;
    if (session->renderer) {
        updated = uv_screen_sync_surface(session->renderer, display_surface,
                                         out_x, out_y, out_w, out_h);
    }
    g_mutex_unlock(&session->renderer_mutex);
    return updated;
}

static void append_forward_frame(UvSession *session, bool format_flag,
                                 const uint8_t *payload, size_t len)
{
    if (!session->has_partner_ip_rev || len > UV_MAX_FRAME_SIZE - 8) return;
    if (!session->tx_batch) {
        session->tx_batch = g_byte_array_sized_new(4096);
    }

    uint8_t hdr[12];
    uv_write_u32_le(hdr, (uint32_t)(8 + len));
    hdr[4] = 0x00;
    hdr[5] = format_flag ? 0x01 : 0x00;
    hdr[6] = session->partner_ip_rev[0];
    hdr[7] = session->partner_ip_rev[1];
    hdr[8] = session->partner_ip_rev[2];
    hdr[9] = session->partner_ip_rev[3];
    uv_write_u16_le(hdr + 10, session->partner_lookup.target_port);

    g_byte_array_append(session->tx_batch, hdr, sizeof(hdr));
    if (len > 0 && payload) {
        g_byte_array_append(session->tx_batch, payload, (guint)len);
    }
}

static void drain_outbound_queue(UvSession *session)
{
    if (!session->relay_sock || !session->connected) return;

    if (session->tx_batch) {
        g_byte_array_set_size(session->tx_batch, 0);
    }

    /* Flush coalesced mouse move when interval has elapsed */
    gint64 now = g_get_monotonic_time();
    bool send_move = false;
    int mx = 0, my = 0;
    uint16_t mflags = 0;

    g_mutex_lock(&session->input_mutex);
    if (session->pending_mouse_move &&
        (now - session->last_mouse_send_time >= UV_MOUSE_COALESCE_INTERVAL_US)) {
        send_move = true;
        mx = session->pending_mouse_x;
        my = session->pending_mouse_y;
        mflags = session->pending_mouse_flags;
        session->pending_mouse_move = false;
        session->has_last_sent_mouse = true;
        session->last_sent_mouse_x = mx;
        session->last_sent_mouse_y = my;
        session->last_sent_mouse_flags = mflags;
        session->last_mouse_send_time = now;
    }
    g_mutex_unlock(&session->input_mutex);

    if (send_move) {
        char move_str[96];
        int len = snprintf(move_str, sizeof(move_str), "8|||512|||%u|||%d|||%d",
                           (unsigned int)mflags, mx, my);
        if (len > 0) {
            append_forward_frame(session, false, (const uint8_t *)move_str, (size_t)len);
        }
    }

    OutboundMsg *msg = NULL;
    while ((msg = g_async_queue_try_pop(session->outbound_queue)) != NULL) {
        append_forward_frame(session, msg->format_flag, msg->payload, msg->len);
        free_outbound_msg(msg);
    }

    if (session->tx_batch && session->tx_batch->len > 0) {
        uv_tls_write_raw(session->relay_sock, session->tx_batch->data, session->tx_batch->len);
        g_byte_array_set_size(session->tx_batch, 0);
    }
}

static bool send_command_keepalive(UvTlsSocket *sock)
{
    uint8_t *ct = NULL;
    size_t ct_len = 0;
    if (!uv_server_cipher_encrypt((const uint8_t *)"2", 1, &ct, &ct_len)) return false;

    uint8_t *env = NULL;
    size_t env_len = 0;
    bool ok = uv_system_envelope_encode(ct, ct_len, true, &env, &env_len);
    g_free(ct);
    if (ok) ok = uv_tls_write_frame(sock, env, env_len);
    g_free(env);
    return ok;
}

void uv_session_captcha_keepalive(gpointer user_data)
{
    UvSession *session = (UvSession *)user_data;
    if (!session || !session->running || !session->cmd_sock) return;

    /* Registration handles a failed connection once the dialog returns. */
    send_command_keepalive(session->cmd_sock);
}

static gpointer uv_session_worker(gpointer user_data)
{
    UvSession *session = (UvSession *)user_data;
    char *err_msg = NULL;

    /* 1+2. Connect the command channel and register. When the server answers
     * with a "60:" captcha challenge instead of a registration reply, show
     * the captcha page and register again on the same connection with the
     * solved token. Reconnect only if that connection has been lost. */
    if (session->captcha_token[0] == '\0') {
        uv_captcha_get_cached_token(session->captcha_token, sizeof(session->captcha_token));
    }

    UvCaptchaChallenge challenge;
    bool retry_captcha_connection = false;
    for (int reg_attempt = 0; reg_attempt < UV_MAX_CAPTCHA_RETRIES; reg_attempt++) {
        if (!session->running) {
            g_free(err_msg);
            return NULL;
        }
        g_free(err_msg);
        err_msg = NULL;
        challenge.esc[0] = '\0';

        if (!session->cmd_sock) {
            session->cmd_sock = uv_tls_connect(UV_DEFAULT_COMMAND_HOST, UV_DEFAULT_PORT,
                                               UV_DEFAULT_COMMAND_HOST, session->insecure_tls, &err_msg);
            if (!session->cmd_sock) {
                if (session->on_closed) session->on_closed(session, err_msg, session->callback_data);
                g_free(err_msg);
                return NULL;
            }
        }

        uv_identity_init(&session->client_ident);
        if (uv_command_register(session->cmd_sock, &session->client_ident,
                                session->captcha_token, &challenge, &err_msg)) {
            break;
        }

        if (retry_captcha_connection && challenge.esc[0] == '\0' &&
            reg_attempt + 1 < UV_MAX_CAPTCHA_RETRIES && session->running) {
            retry_captcha_connection = false;
            uv_tls_close(session->cmd_sock);
            session->cmd_sock = NULL;
            continue;
        }

        if (challenge.esc[0] != '\0' && reg_attempt + 1 < UV_MAX_CAPTCHA_RETRIES &&
            session->on_captcha_request && session->running) {
            char *token = NULL;
            if (session->on_captcha_request(session, &challenge, &token, session->callback_data) && token) {
                g_strlcpy(session->captcha_token, token, sizeof(session->captcha_token));
                uv_captcha_set_cached_token(token);
                g_free(token);
                retry_captcha_connection = true;
                continue;
            }
            g_free(token);
            g_free(err_msg);
            err_msg = g_strdup("Connection stopped: UltraViewer requires solving its captcha "
                               "before this computer can connect");
        }

        if (session->on_closed) session->on_closed(session, err_msg, session->callback_data);
        g_free(err_msg);
        return NULL;
    }

    /* 3. Partner Lookup with password retry */
    int auth_attempts = 0;
    while (auth_attempts < 3) {
        auth_attempts++;
        if (uv_command_lookup(session->cmd_sock, &session->client_ident,
                               session->partner_id, session->partner_password,
                               &session->partner_lookup, &err_msg)) {
            break;
        }

        /* Check if error was rejected password (status 2) and prompt user for retry */
        if (session->partner_lookup.status == 2 && session->on_auth_request) {
            g_free(err_msg);
            err_msg = NULL;
            char *retry_pwd = NULL;
            if (session->on_auth_request(session, &retry_pwd, session->callback_data) && retry_pwd) {
                g_strlcpy(session->partner_password, retry_pwd, sizeof(session->partner_password));
                g_free(retry_pwd);
                continue;
            }
        }

        if (session->on_closed) session->on_closed(session, err_msg, session->callback_data);
        g_free(err_msg);
        return NULL;
    }

    /* Cache reversed partner IPv4 bytes once for fast outbound framing */
    {
        struct in_addr addr;
        if (inet_pton(AF_INET, session->partner_lookup.partner_ip, &addr) == 1) {
            uint32_t net = (uint32_t)addr.s_addr;
            session->partner_ip_rev[0] = (uint8_t)((net >> 24) & 0xFF);
            session->partner_ip_rev[1] = (uint8_t)((net >> 16) & 0xFF);
            session->partner_ip_rev[2] = (uint8_t)((net >> 8) & 0xFF);
            session->partner_ip_rev[3] = (uint8_t)(net & 0xFF);
            session->has_partner_ip_rev = true;
        }
    }

    /* 4. Connect Relay Channel */
    const char *relay_host = session->partner_lookup.relay_hostname[0] ?
                             session->partner_lookup.relay_hostname : UV_DEFAULT_COMMAND_HOST;

    session->relay_sock = uv_tls_connect(session->partner_lookup.relay_ip, UV_DEFAULT_PORT,
                                         relay_host,
                                         session->insecure_tls, &err_msg);
    if (!session->relay_sock) {
        if (session->on_closed) session->on_closed(session, err_msg, session->callback_data);
        g_free(err_msg);
        return NULL;
    }

    /* 5. Transmit Partner Login */
    uv_random_string(session->connection_hash, 16, "0123456789abcdefghijklmnopqrstuvwxyz");

    char *login_msg = uv_create_login_message(&session->client_ident,
                                              &session->partner_lookup,
                                              session->partner_password,
                                              session->display_name,
                                              0,
                                              session->quality_preset,
                                              session->connection_hash);

    uint8_t *login_env = NULL;
    size_t login_env_len = 0;
    uv_forward_envelope_encode(session->partner_lookup.partner_ip,
                               session->partner_lookup.target_port,
                               false,
                               (const uint8_t *)login_msg, strlen(login_msg),
                               &login_env, &login_env_len);
    g_free(login_msg);

    if (!uv_tls_write_frame(session->relay_sock, login_env, login_env_len)) {
        g_free(login_env);
        if (session->on_closed) session->on_closed(session, "Failed to send login message", session->callback_data);
        return NULL;
    }
    g_free(login_env);

    gint64 now = g_get_monotonic_time();
    session->last_relay_ping_time = now;
    session->last_peer_heartbeat_time = now;
    session->last_cmd_keepalive_time = now;

    /* 6. Event Loop */
    while (session->running) {
        struct pollfd pfds[3];
        pfds[0].fd = uv_tls_get_fd(session->relay_sock);
        pfds[0].events = POLLIN;
        pfds[1].fd = uv_tls_get_fd(session->cmd_sock);
        pfds[1].events = POLLIN;
        pfds[2].fd = session->wake_pipe[0];
        pfds[2].events = POLLIN;

        int poll_timeout_ms = 200;
        g_mutex_lock(&session->input_mutex);
        if (session->pending_mouse_move) {
            gint64 elapsed = g_get_monotonic_time() - session->last_mouse_send_time;
            if (elapsed >= UV_MOUSE_COALESCE_INTERVAL_US) {
                poll_timeout_ms = 0;
            } else {
                poll_timeout_ms = (int)((UV_MOUSE_COALESCE_INTERVAL_US - elapsed + 999) / 1000);
                if (poll_timeout_ms < 1) poll_timeout_ms = 1;
            }
        }
        g_mutex_unlock(&session->input_mutex);

        /* Never sleep in poll() while OpenSSL already holds buffered TLS data */
        if (uv_tls_has_pending(session->relay_sock) || uv_tls_has_pending(session->cmd_sock)) {
            poll_timeout_ms = 0;
        }

        poll(pfds, 3, poll_timeout_ms);
        if (!session->running) break;

        now = g_get_monotonic_time();

        /* Drain wake pipe if triggered */
        if (pfds[2].revents & POLLIN) {
            uint8_t dummy[64];
            while (read(session->wake_pipe[0], dummy, sizeof(dummy)) > 0) {}
        }

        /* Drain any queued outbound messages */
        drain_outbound_queue(session);

        /* Read relay socket (drain up to 16 buffered TLS frames per wake) */
        for (int batch = 0;
             batch < 16 && session->running &&
             ((batch == 0 && (pfds[0].revents & POLLIN)) ||
              uv_tls_has_pending(session->relay_sock));
             batch++) {
            uint8_t *payload = NULL;
            size_t payload_len = 0;
            if (!uv_tls_read_frame(session->relay_sock, &payload, &payload_len, 5000, NULL)) {
                break;
            }
            UvEnvelope env;
            if (uv_envelope_decode(payload, payload_len, &env)) {
                    if (env.type == UV_ENVELOPE_FORWARD && env.payload_len > 0) {
                        GArray *parts = NULL;
                        if (uv_multipart_decode(env.payload, env.payload_len, &parts) && parts->len > 0) {
                            const UvPart *p0 = &g_array_index(parts, UvPart, 0);
                            uint8_t cmd = p0->len > 0 ? p0->data[0] : 0xFF;

                            switch (cmd) {
                            case 0: { /* Screen Initialization */
                                UvScreenInit init;
                                if (uv_parse_screen_init(parts, &init, NULL)) {
                                    g_mutex_lock(&session->renderer_mutex);
                                    bool force_reset = session->pending_screen_refresh;
                                    session->pending_screen_refresh = false;
                                    if (session->renderer && !force_reset &&
                                        session->renderer->width == init.width &&
                                        session->renderer->height == init.height) {
                                        /* Same geometry: preserve tile cache, update tile size/origins */
                                        g_mutex_lock(&session->renderer->mutex);
                                        if (init.tile_size > 0 && init.tile_size <= 255) {
                                            session->renderer->tile_size = init.tile_size;
                                        }
                                        session->renderer->virtual_origin_x = init.virtual_origin_x;
                                        session->renderer->virtual_origin_y = init.virtual_origin_y;
                                        g_mutex_unlock(&session->renderer->mutex);
                                    } else {
                                        if (session->renderer) {
                                            uv_screen_renderer_free(session->renderer);
                                        }
                                        session->renderer = uv_screen_renderer_new(&init, session->custom_dict_path);
                                    }
                                    g_mutex_unlock(&session->renderer_mutex);
                                    session->connected = true;

                                    /* Ack initialization: send ASCII "17" */
                                    uv_session_queue_outbound(session, false, (const uint8_t *)"17", 2);

                                    /* Enable/disable remote cursor: send "28|||1" or "28|||0" */
                                    const char *cur_cmd = session->show_cursor ? "28|||1" : "28|||0";
                                    uv_session_queue_outbound(session, false, (const uint8_t *)cur_cmd, strlen(cur_cmd));

                                    /* Request remote computer sound if enabled */
                                    if (session->sound_enabled) {
                                        uint8_t *utf16_snd = NULL;
                                        size_t snd_len = 0;
                                        if (uv_utf8_to_utf16le("46|||-1", &utf16_snd, &snd_len)) {
                                            uv_session_queue_outbound(session, true, utf16_snd, snd_len);
                                            g_free(utf16_snd);
                                        }
                                    }
                                    drain_outbound_queue(session);

                                    if (session->on_connected) {
                                        session->on_connected(session, init.width, init.height, session->callback_data);
                                    }
                                }
                                break;
                            }
                            case 1: { /* Screen Frame */
                                if (session->renderer) {
                                    char *frame_err = NULL;
                                    if (uv_screen_apply_frame(session->renderer, parts, &frame_err)) {
                                        /* Ack frame: send ASCII "18" */
                                        uv_session_queue_outbound(session, false, (const uint8_t *)"18", 2);
                                        drain_outbound_queue(session);

                                        if (session->on_frame_ready) {
                                            session->on_frame_ready(session, session->callback_data);
                                        }
                                    } else {
                                        g_warning("[uv_screen] frame decode failed: %s",
                                                  frame_err ? frame_err : "unknown error");
                                        g_free(frame_err);
                                        /* Decode error, still ack to maintain sequence flow */
                                        uv_session_queue_outbound(session, false, (const uint8_t *)"18", 2);
                                        drain_outbound_queue(session);
                                    }
                                }
                                break;
                            }
                            case 3: { /* Cursor selection */
                                GdkCursor *cur = NULL;
                                int32_t missing_hash = 0;
                                if (uv_cursor_handle_selection(session->cursor_mgr, parts, &cur, &missing_hash)) {
                                    if (cur) {
                                        if (session->on_cursor_change) {
                                            session->on_cursor_change(session, cur, session->callback_data);
                                        }
                                        g_object_unref(cur);
                                    }
                                } else if (missing_hash != 0) {
                                    char req[32];
                                    g_snprintf(req, sizeof(req), "4|||%d", missing_hash);
                                    uv_session_queue_outbound(session, false, (const uint8_t *)req, strlen(req));
                                    drain_outbound_queue(session);
                                }
                                break;
                            }
                            case 4: { /* Cursor shape transfer */
                                GdkCursor *cur = NULL;
                                if (uv_cursor_handle_shape_transfer(session->cursor_mgr, parts, &cur) && cur) {
                                    if (session->on_cursor_change) {
                                        session->on_cursor_change(session, cur, session->callback_data);
                                    }
                                    g_object_unref(cur);
                                }
                                break;
                            }
                            case 12: { /* In-session Chat */
                                if (parts->len >= 2) {
                                    const UvPart *p1 = &g_array_index(parts, UvPart, 1);
                                    char *chat_text = NULL;
                                    if (uv_utf16le_to_utf8(p1->data, p1->len, &chat_text)) {
                                        if (session->on_chat_received) {
                                            session->on_chat_received(session, chat_text, session->callback_data);
                                        }
                                        g_free(chat_text);
                                    }
                                }
                                break;
                            }
                            case 28: { /* Remote cursor coordinates */
                                int16_t rx = 0, ry = 0;
                                if (uv_cursor_handle_position(session->cursor_mgr, parts, &rx, &ry)) {
                                    if (session->on_cursor_position) {
                                        session->on_cursor_position(session, rx, ry, session->callback_data);
                                    }
                                }
                                break;
                            }
                            case 5:
                            case 33: { /* Text clipboard (uncompressed 5 or zstd 33) */
                                char *clip_text = uv_clipboard_decode_host_to_viewer(parts);
                                if (clip_text) {
                                    if (session->on_clipboard_received) {
                                        session->on_clipboard_received(session, clip_text, session->callback_data);
                                    }
                                    g_free(clip_text);
                                }
                                break;
                            }
                            case 42: { /* Silence audio packet */
                                if (session->sound_enabled && session->audio && parts->len >= 2) {
                                    const UvPart *p1 = &g_array_index(parts, UvPart, 1);
                                    if (p1->len >= 4) {
                                        int32_t n = uv_read_i32_le(p1->data);
                                        if (n > 0) {
                                            uv_audio_play_silence(session->audio, (size_t)n);
                                        }
                                    }
                                }
                                break;
                            }
                            case 43: { /* G.722 Audio packet */
                                if (session->audio && parts->len >= 2) {
                                    const UvPart *p1 = &g_array_index(parts, UvPart, 1);
                                    if (p1->len > 0) {
                                        if (session->sound_enabled) {
                                            uv_audio_decode_and_play(session->audio, p1->data, p1->len);
                                        } else {
                                            uv_audio_decode_discard(session->audio, p1->data, p1->len);
                                        }
                                    }
                                }
                                break;
                            }
                            case 13:
                            case 14:
                            case 15:
                            case 16:
                            case 21: { /* File transfer */
                                if (session->ft_mgr) {
                                    uv_ft_handle_parts(session->ft_mgr, parts);
                                }
                                break;
                            }
                            case 48: { /* Tile size update */
                                if (session->renderer) {
                                    uv_screen_set_tile_size(session->renderer, parts);
                                }
                                break;
                            }
                            case 27:
                            case 41:
                            case 54: { /* Remote disconnected */
                                session->running = false;
                                break;
                            }
                            default:
                                break;
                            }
                            g_array_free(parts, TRUE);
                        } else if (env.format_flag) {
                            /* UTF-16LE text messages (legacy clipboard or chat) */
                            char *clip_legacy = uv_clipboard_decode_legacy(env.payload, env.payload_len);
                            if (clip_legacy) {
                                if (session->on_clipboard_received) {
                                    session->on_clipboard_received(session, clip_legacy, session->callback_data);
                                }
                                g_free(clip_legacy);
                            }
                        }
                    }
                }
            g_free(payload);
        }

        /* Read command socket (drain keepalives) */
        if ((pfds[1].revents & POLLIN) || uv_tls_has_pending(session->cmd_sock)) {
            uint8_t *cmd_payload = NULL;
            size_t cmd_len = 0;
            if (uv_tls_read_frame(session->cmd_sock, &cmd_payload, &cmd_len, 0, NULL)) {
                g_free(cmd_payload);
            }
        }

        /* 10-second Relay Keepalive Ping */
        if (now - session->last_relay_ping_time >= 10 * G_USEC_PER_SEC) {
            uint8_t *ping_env = NULL;
            size_t ping_len = 0;
            uv_system_envelope_encode((const uint8_t *)"ping", 4, false, &ping_env, &ping_len);
            uv_tls_write_frame(session->relay_sock, ping_env, ping_len);
            g_free(ping_env);
            session->last_relay_ping_time = now;
        }

        /* 10-second Peer Heartbeat ("20") */
        if (session->connected && now - session->last_peer_heartbeat_time >= 10 * G_USEC_PER_SEC) {
            uv_session_queue_outbound(session, false, (const uint8_t *)"20", 2);
            session->last_peer_heartbeat_time = now;
        }

        /* 60-second Command Keepalive (3DES("2")) */
        if (now - session->last_cmd_keepalive_time >= 60 * G_USEC_PER_SEC) {
            send_command_keepalive(session->cmd_sock);
            session->last_cmd_keepalive_time = now;
        }
    }

    /* Send disconnect notice Command 19 before closing */
    if (session->relay_sock && session->connected) {
        uint8_t *env = NULL;
        size_t env_len = 0;
        uv_forward_envelope_encode(session->partner_lookup.partner_ip,
                                   session->partner_lookup.target_port,
                                   false,
                                   (const uint8_t *)"19", 2,
                                   &env, &env_len);
        uv_tls_write_frame(session->relay_sock, env, env_len);
        g_free(env);
    }

    if (session->relay_sock) {
        uv_tls_close(session->relay_sock);
        session->relay_sock = NULL;
    }
    if (session->cmd_sock) {
        uv_tls_close(session->cmd_sock);
        session->cmd_sock = NULL;
    }

    if (session->on_closed) {
        session->on_closed(session, "Session ended", session->callback_data);
    }

    return NULL;
}

bool uv_session_start(UvSession *session)
{
    if (!session || session->running) return false;
    session->running = true;
    session->connected = false;
    session->worker_thread = g_thread_new("uv-session", uv_session_worker, session);
    return (session->worker_thread != NULL);
}

void uv_session_stop(UvSession *session)
{
    if (!session || !session->running) return;
    session->running = false;

    if (session->wake_pipe[1] >= 0) {
        uint8_t b = 1;
        if (write(session->wake_pipe[1], &b, 1) < 0) {}
    }

    if (session->relay_sock) {
        int fd = uv_tls_get_fd(session->relay_sock);
        if (fd >= 0) shutdown(fd, SHUT_RDWR);
    }
    if (session->cmd_sock) {
        int fd = uv_tls_get_fd(session->cmd_sock);
        if (fd >= 0) shutdown(fd, SHUT_RDWR);
    }

    if (session->worker_thread) {
        g_thread_join(session->worker_thread);
        session->worker_thread = NULL;
    }
}
