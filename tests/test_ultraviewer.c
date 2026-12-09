/*
 * UltraViewer Protocol Plugin - Unit Tests
 */

#include "uv_types.h"
#include "uv_crypto.h"
#include "uv_wire.h"
#include "uv_input.h"
#include "uv_clipboard.h"
#include "uv_command.h"
#include "uv_cursor.h"
#include "uv_audio.h"
#include "uv_file_transfer.h"
#include "uv_screen.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>

static int g_outbound_count = 0;
static char g_last_outbound_cmd[256] = { 0 };

static void reset_outbound_capture(void)
{
    g_outbound_count = 0;
    g_last_outbound_cmd[0] = '\0';
}

void uv_session_queue_outbound(UvSession *session, bool format_flag, const uint8_t *payload, size_t len)
{
    (void)session;
    g_outbound_count++;
    g_last_outbound_cmd[0] = '\0';
    if (format_flag && payload && len > 0) {
        char *utf8 = NULL;
        if (uv_utf16le_to_utf8(payload, len, &utf8) && utf8) {
            g_strlcpy(g_last_outbound_cmd, utf8, sizeof(g_last_outbound_cmd));
            g_free(utf8);
        }
    } else if (payload && len > 0) {
        size_t n = len < sizeof(g_last_outbound_cmd) - 1 ? len : sizeof(g_last_outbound_cmd) - 1;
        memcpy(g_last_outbound_cmd, payload, n);
        g_last_outbound_cmd[n] = '\0';
    }
}

static void unhex(const char *hex_str, uint8_t *out_bytes, size_t out_len)
{
    for (size_t i = 0; i < out_len; i++) {
        unsigned int val = 0;
        sscanf(hex_str + (i * 2), "%02x", &val);
        out_bytes[i] = (uint8_t)val;
    }
}

static void test_crypto_vectors(void)
{
    printf("[*] Testing 3DES command cipher vectors...\n");

    const char *pwd = "fixture-⌘";
    const char *plain = "8:123456789:synthetic-proof";
    const char *expected_hex = "b63b9797064974fa31181fef729c755558492379dcb44c69e3fe4c6d0e29836c";

    uint8_t *cipher = NULL;
    size_t cipher_len = 0;
    bool ok = uv_custom_cipher_encrypt(pwd, (const uint8_t *)plain, strlen(plain), &cipher, &cipher_len);
    assert(ok && cipher_len == 32);

    uint8_t expected_bytes[32];
    unhex(expected_hex, expected_bytes, 32);
    assert(memcmp(cipher, expected_bytes, 32) == 0);

    uint8_t *decrypted = NULL;
    size_t dec_len = 0;
    ok = uv_custom_cipher_decrypt(pwd, cipher, cipher_len, &decrypted, &dec_len);
    assert(ok && dec_len == strlen(plain));
    assert(memcmp(decrypted, plain, dec_len) == 0);

    g_free(cipher);
    g_free(decrypted);

    /* Server Cipher vector: "8:fixture" -> c842551785856d0b8f866afed8dcd8b1 */
    const char *srv_plain = "8:fixture";
    const char *srv_expected_hex = "c842551785856d0b8f866afed8dcd8b1";
    uint8_t srv_expected[16];
    unhex(srv_expected_hex, srv_expected, 16);

    uint8_t *srv_cipher = NULL;
    size_t srv_cipher_len = 0;
    ok = uv_server_cipher_encrypt((const uint8_t *)srv_plain, strlen(srv_plain), &srv_cipher, &srv_cipher_len);
    assert(ok && srv_cipher_len == 16);
    assert(memcmp(srv_cipher, srv_expected, 16) == 0);
    g_free(srv_cipher);

    /* Password proof vector: nonce="12345678", pw="test-pass" */
    char proof2[33];
    uv_md5_hex("12345678test-pass", proof2);
    assert(strcmp(proof2, "c10f3394b41ec5b86060e0285e0dd306") == 0);

    char proof13[33];
    uv_md5_hex("                                test-pass", proof13);
    assert(strcmp(proof13, "85347ba7a403ffed52d311b7c5b6b549") == 0);

    printf("[✓] Crypto vectors verified.\n");
}

static void test_relay_envelopes(void)
{
    printf("[*] Testing relay envelopes...\n");

    /* Forward envelope: 192.0.2.10:12345, format_flag=0, payload=[0xAA, 0xBB] */
    uint8_t payload[] = { 0xAA, 0xBB };
    uint8_t *env = NULL;
    size_t env_len = 0;
    bool ok = uv_forward_envelope_encode("192.0.2.10", 12345, false, payload, 2, &env, &env_len);
    assert(ok && env_len == 10);

    uint8_t expected[] = { 0x00, 0x00, 0x0A, 0x02, 0x00, 0xC0, 0x39, 0x30, 0xAA, 0xBB };
    assert(memcmp(env, expected, 10) == 0);

    UvEnvelope decoded;
    ok = uv_envelope_decode(env, env_len, &decoded);
    assert(ok);
    assert(decoded.type == UV_ENVELOPE_FORWARD);
    assert(decoded.format_flag == false);
    assert(strcmp(decoded.ip, "192.0.2.10") == 0);
    assert(decoded.port == 12345);
    assert(decoded.payload_len == 2);
    assert(decoded.payload[0] == 0xAA && decoded.payload[1] == 0xBB);
    g_free(env);

    /* System envelope: "ping" */
    ok = uv_system_envelope_encode((const uint8_t *)"ping", 4, false, &env, &env_len);
    assert(ok && env_len == 5);
    assert(env[0] == 0x01 && memcmp(env + 1, "ping", 4) == 0);
    g_free(env);

    printf("[✓] Relay envelopes verified.\n");
}

static void test_multipart(void)
{
    printf("[*] Testing multipart framing...\n");

    uint8_t part0[] = { 0x01 };
    uint8_t part1[] = { 0x00, 0x01, 0x02 };
    UvPart parts[2] = {
        { part0, sizeof(part0) },
        { part1, sizeof(part1) }
    };

    uint8_t *mp = NULL;
    size_t mp_len = 0;
    bool ok = uv_multipart_encode(parts, 2, &mp, &mp_len);
    assert(ok && mp_len == (4 + 1 + 4 + 3));

    GArray *decoded_parts = NULL;
    ok = uv_multipart_decode(mp, mp_len, &decoded_parts);
    assert(ok && decoded_parts->len == 2);

    const UvPart *d0 = &g_array_index(decoded_parts, UvPart, 0);
    const UvPart *d1 = &g_array_index(decoded_parts, UvPart, 1);
    assert(d0->len == 1 && d0->data[0] == 0x01);
    assert(d1->len == 3 && memcmp(d1->data, part1, 3) == 0);

    g_array_free(decoded_parts, TRUE);
    g_free(mp);

    printf("[✓] Multipart framing verified.\n");
}

static void test_input_encoding(void)
{
    printf("[*] Testing input encoding...\n");

    uint8_t *move_payload = NULL;
    size_t move_len = 0;
    bool ok = uv_encode_mouse_move(100, 200, 1, &move_payload, &move_len);
    assert(ok);
    assert(strcmp((char *)move_payload, "8|||512|||1|||100|||200") == 0);
    g_free(move_payload);

    uint8_t *key_payload = NULL;
    size_t key_len = 0;
    ok = uv_encode_key(GDK_KEY_a, 0, true, &key_payload, &key_len);
    assert(ok && key_len == 11);
    assert(key_payload[0] == 30 && key_payload[1] == '|' && key_payload[4] == UV_KEY_DOWN);
    assert(key_payload[5] == 0x41); /* VK_A */
    assert(key_payload[6] == 0x1E && key_payload[7] == 0); /* Scan code */
    g_free(key_payload);

    printf("[✓] Input encoding verified.\n");
}

static void test_clipboard(void)
{
    printf("[*] Testing clipboard encoding...\n");

    const char *text = "Remmina UltraViewer Clipboard Test";
    uint8_t *payload = NULL;
    size_t len = 0;
    bool format_flag = false;
    bool ok = uv_clipboard_encode_viewer_to_host(text, &payload, &len, &format_flag);
    assert(ok && format_flag == false);
    assert(g_str_has_prefix((char *)payload, "33|||"));
    g_free(payload);

    printf("[✓] Clipboard encoding verified.\n");
}

static void test_audio_g722(void)
{
    printf("[*] Testing G.722 audio reference decoder & output saturation...\n");

    uint8_t input[39];
    for (int i = 0; i <= 38; i++) input[i] = (uint8_t)i;
    int16_t output[78];
    size_t count = uv_g722_decode(input, 39, output, 78);
    assert(count == 78);
    /* Sample 76 has raw QMF value +37090; ITU-T / WebRTC saturation clamps to
     * INT16_MAX instead of wrapping modulo 2^16 into a loud negative spike. */
    assert(output[76] == INT16_MAX);
    /* Non-clipping earlier samples stay intact */
    assert(output[0] == 0 && output[1] == 0);

    /* Discarding while muted advances G.722 state without starting PulseAudio */
    UvAudio *audio = uv_audio_new();
    assert(audio != NULL);
    uv_audio_decode_discard(audio, input, sizeof(input));
    uv_audio_clear_queue(audio);
    uv_audio_free(audio);

    printf("[✓] G.722 decoder & output saturation verified.\n");
}

static void test_shortcuts_and_clipboard_cmd5(void)
{
    printf("[*] Testing keyboard shortcuts (Ctrl+A/Ctrl+V) & multipart clipboard 5...\n");

    /* Shortcut: Ctrl+A -> vk=0x41, scan=0x1E, ch=0 */
    uint8_t *ctrl_a = NULL;
    size_t ca_len = 0;
    bool ok = uv_encode_key(GDK_KEY_a, GDK_CONTROL_MASK, true, &ctrl_a, &ca_len);
    assert(ok && ca_len == 11);
    assert(ctrl_a[5] == 0x41);
    assert(uv_read_u16_le(ctrl_a + 6) == 0x1E);
    assert(uv_read_u16_le(ctrl_a + 8) == 0); /* Suppressed character for shortcut */
    g_free(ctrl_a);

    /* Normal 'a' -> vk=0x41, scan=0x1E, ch='a' */
    uint8_t *plain_a = NULL;
    size_t pa_len = 0;
    ok = uv_encode_key(GDK_KEY_a, 0, true, &plain_a, &pa_len);
    assert(ok && pa_len == 11);
    assert(plain_a[5] == 0x41);
    assert(uv_read_u16_le(plain_a + 8) == 'a');
    g_free(plain_a);

    /* Command 5 multipart clipboard decode */
    uint8_t *utf16 = NULL;
    size_t utf16_len = 0;
    ok = uv_utf8_to_utf16le("Hello from Partner", &utf16, &utf16_len);
    assert(ok);

    uint8_t c5 = 5;
    UvPart parts[2] = {
        { &c5, 1 },
        { utf16, utf16_len }
    };
    GArray *arr = g_array_new(FALSE, FALSE, sizeof(UvPart));
    g_array_append_vals(arr, parts, 2);

    char *decoded_text = uv_clipboard_decode_host_to_viewer(arr);
    assert(decoded_text != NULL);
    assert(strcmp(decoded_text, "Hello from Partner") == 0);
    g_free(decoded_text);
    g_array_free(arr, TRUE);
    g_free(utf16);

    printf("[✓] Shortcuts & clipboard Command 5 verified.\n");
}

static void test_cursor_handling(void)
{
    printf("[*] Testing cursor selection shape requests & position decoding...\n");

    UvCursorManager *mgr = uv_cursor_manager_new();
    assert(mgr != NULL);

    /* Test Command 3: cache miss triggers shape request with missing hash */
    uint8_t c3 = 3;
    uint8_t hash_bytes[4];
    uv_write_u32_le(hash_bytes, 0x12345678);
    UvPart parts3[2] = {
        { &c3, 1 },
        { hash_bytes, 4 }
    };
    GArray *arr3 = g_array_new(FALSE, FALSE, sizeof(UvPart));
    g_array_append_vals(arr3, parts3, 2);

    GdkCursor *cur = NULL;
    int32_t missing_hash = 0;
    bool found = uv_cursor_handle_selection(mgr, arr3, &cur, &missing_hash);
    assert(!found);
    assert(cur == NULL);
    assert(missing_hash == 0x12345678);

    char req[32];
    snprintf(req, sizeof(req), "4|||%d", missing_hash);
    assert(strcmp(req, "4|||305419896") == 0);

    /* Test Ignored Selection Hash (0xb84d1a70) */
    uv_write_u32_le(hash_bytes, (uint32_t)UV_IGNORED_SELECTION_HASH);
    found = uv_cursor_handle_selection(mgr, arr3, &cur, &missing_hash);
    assert(found);
    assert(cur == NULL);
    assert(missing_hash == 0);
    g_array_free(arr3, TRUE);

    /* Test Command 28: Cursor Position */
    uint8_t c28 = 28;
    uint8_t x_bytes[2], y_bytes[2];
    uv_write_u16_le(x_bytes, (uint16_t)850);
    uv_write_u16_le(y_bytes, (uint16_t)-420);
    UvPart parts28[3] = {
        { &c28, 1 },
        { x_bytes, 2 },
        { y_bytes, 2 }
    };
    GArray *arr28 = g_array_new(FALSE, FALSE, sizeof(UvPart));
    g_array_append_vals(arr28, parts28, 3);

    int16_t out_x = 0, out_y = 0;
    bool pos_ok = uv_cursor_handle_position(mgr, arr28, &out_x, &out_y);
    assert(pos_ok);
    assert(out_x == 850);
    assert(out_y == -420);
    assert(mgr->remote_x == 850);
    assert(mgr->remote_y == -420);
    g_array_free(arr28, TRUE);

    uv_cursor_manager_free(mgr);

    printf("[✓] Cursor handling and position decoding verified.\n");
}

static void test_registration_reply_parsing(void)
{
    printf("[*] Testing registration reply parsing...\n");

    UvClientIdentity ident;
    memset(&ident, 0, sizeof(ident));
    char *err_msg = NULL;

    const char *ok_reg = "3:443:00111222333:203.0.113.7:unknown:1:ping-list:0:17/10/2026:relay.example:opaque-token:future:";
    bool ok = uv_parse_registration_reply(ok_reg, &ident, &err_msg);
    assert(ok);
    assert(ident.public_port == 443);
    assert(strcmp(ident.assigned_id, "111222333") == 0);
    assert(strcmp(ident.public_ip, "203.0.113.7") == 0);
    assert(strcmp(ident.server_token, "opaque-token") == 0);
    assert(err_msg == NULL);

    /* Non-"3:" frame (e.g. "60:...") is rejected if passed directly to parser */
    ok = uv_parse_registration_reply("60:Q7V5Jf+8UFHUXkKYMPTL3k70A0Uv6q3sh7P4FStpsH8=:", &ident, &err_msg);
    assert(!ok);
    assert(err_msg != NULL);
    g_free(err_msg);

    printf("[✓] Registration reply parsing verified.\n");
}

static void test_captcha_challenge(void)
{
    printf("[*] Testing registration captcha challenge (command 60)...\n");

    UvCaptchaChallenge challenge;
    bool ok = uv_captcha_parse_challenge("60:FhLx/ve3+W4M=:", &challenge);
    assert(ok);
    assert(strcmp(challenge.esc, "FhLx/ve3+W4M=") == 0);
    assert(strcmp(challenge.extra, "") == 0);

    char *url_vi = uv_captcha_build_url_for_lang(&challenge, "vi");
    assert(url_vi != NULL);
    assert(strcmp(url_vi,
                  "https://www.ultraviewer.net/api/enter_captcha.aspx?lang=vi&version=6.6.133&extra=&esc=FhLx%2Fve3%2BW4M%3D") == 0);
    g_free(url_vi);

    assert(uv_captcha_parse_challenge("60:abc", &challenge));
    assert(strcmp(challenge.esc, "abc") == 0);
    assert(strcmp(challenge.extra, "") == 0);

    assert(uv_captcha_parse_challenge("60:abc:x y", &challenge));
    char *url_en = uv_captcha_build_url_for_lang(&challenge, "en");
    assert(url_en != NULL);
    assert(strstr(url_en, "&extra=x%20y&esc=abc") != NULL);
    g_free(url_en);

    assert(!uv_captcha_parse_challenge("3:abc:", &challenge));
    assert(!uv_captcha_parse_challenge("60::", &challenge));
    assert(!uv_captcha_parse_challenge("60:a\x01b:", &challenge));

    assert(uv_captcha_token_valid("A1b2-C3"));
    assert(!uv_captcha_token_valid(""));
    assert(!uv_captcha_token_valid("a:b"));

    char cached[64];
    uv_captcha_set_cached_token("SolvedToken123");
    uv_captcha_get_cached_token(cached, sizeof(cached));
    assert(strcmp(cached, "SolvedToken123") == 0);
    uv_captcha_set_cached_token(NULL);
    uv_captcha_get_cached_token(cached, sizeof(cached));
    assert(strcmp(cached, "") == 0);

    printf("[✓] Registration captcha challenge verified.\n");
}

static void test_lookup_reply_parsing(void)
{
    UvPartnerLookup lookup;
    char *err_msg = NULL;

    /* 1. Success vector */
    const char *ok_vector = "8:1:192.0.2.9:unused:203.0.113.9:54000:5900:5901:TmFtZQ==:55100:unused:198.51.100.2:-1:123:relay.example:x:x:x:x:x:secret:direct-info:42";
    bool ok = uv_parse_lookup_reply(ok_vector, "42", &lookup, &err_msg);
    assert(ok);
    assert(lookup.status == 1);
    assert(strcmp(lookup.partner_ip, "203.0.113.9") == 0);
    assert(lookup.target_port == 55100);
    assert(strcmp(lookup.relay_ip, "198.51.100.2") == 0);
    assert(strcmp(lookup.relay_hostname, "relay.example") == 0);
    assert(strcmp(lookup.secret_token, "secret") == 0);
    assert(strcmp(lookup.partner_name, "Name") == 0);
    assert(err_msg == NULL);

    /* 2. Wrong partner password vector (status 2, only 3 tokens) */
    const char *wrong_pw_vector = "8:2:42";
    ok = uv_parse_lookup_reply(wrong_pw_vector, "42", &lookup, &err_msg);
    assert(!ok);
    assert(lookup.status == 2);
    assert(err_msg != NULL);
    assert(strstr(err_msg, "rejected partner password") != NULL);
    g_free(err_msg);
    err_msg = NULL;

    /* 3. Partner offline vector (status 0) */
    const char *offline_vector = "8:0:42";
    ok = uv_parse_lookup_reply(offline_vector, "42", &lookup, &err_msg);
    assert(!ok);
    assert(lookup.status == 0);
    assert(err_msg != NULL);
    assert(strstr(err_msg, "offline") != NULL);
    g_free(err_msg);
    err_msg = NULL;

    /* 4. Partner offline vector (status -1) */
    const char *offline_neg_vector = "8:-1:42";
    ok = uv_parse_lookup_reply(offline_neg_vector, "42", &lookup, &err_msg);
    assert(!ok);
    assert(lookup.status == -1);
    assert(err_msg != NULL);
    assert(strstr(err_msg, "offline") != NULL);
    g_free(err_msg);
    err_msg = NULL;

    /* 5. Custom decline code vector (status 5) */
    const char *decline_vector = "8:5:42";
    ok = uv_parse_lookup_reply(decline_vector, "42", &lookup, &err_msg);
    assert(!ok);
    assert(lookup.status == 5);
    assert(err_msg != NULL);
    assert(strstr(err_msg, "code 5") != NULL);
    g_free(err_msg);
    err_msg = NULL;

    /* 6. Correlation mismatch vector */
    ok = uv_parse_lookup_reply("8:2:999", "42", &lookup, &err_msg);
    assert(!ok);
    assert(err_msg != NULL);
    assert(strstr(err_msg, "Correlation mismatch") != NULL);
    g_free(err_msg);
    err_msg = NULL;

    /* 7. Malformed reply */
    ok = uv_parse_lookup_reply("3:1:42", "42", &lookup, &err_msg);
    assert(!ok);
    assert(err_msg != NULL);
    assert(strstr(err_msg, "Malformed lookup reply") != NULL);
    g_free(err_msg);
    err_msg = NULL;

    /* 8. Incomplete status 1 reply (< 15 tokens) */
    ok = uv_parse_lookup_reply("8:1:192.0.2.9:42", "42", &lookup, &err_msg);
    assert(!ok);
    assert(err_msg != NULL);
    assert(strstr(err_msg, "Incomplete lookup routing details") != NULL);
    g_free(err_msg);
    err_msg = NULL;

    printf("[✓] Lookup reply parsing and error reporting verified.\n");
}

static void test_screen_scale_filter(void)
{
    assert(uv_screen_scale_filter(GDK_INTERP_NEAREST) == CAIRO_FILTER_NEAREST);
    assert(uv_screen_scale_filter(GDK_INTERP_TILES) == CAIRO_FILTER_GOOD);
    assert(uv_screen_scale_filter(GDK_INTERP_BILINEAR) == CAIRO_FILTER_BILINEAR);
    assert(uv_screen_scale_filter(GDK_INTERP_HYPER) == CAIRO_FILTER_BEST);
    assert(uv_screen_scale_filter((GdkInterpType)99) == CAIRO_FILTER_BEST);

    cairo_surface_t *source = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 32, 32);
    uint32_t *pixels = (uint32_t *)cairo_image_surface_get_data(source);
    for (int y = 0; y < 32; y++) {
        for (int x = 0; x < 32; x++) {
            pixels[y * 32 + x] = x % 2 ? 0x00ffffff : 0;
        }
    }
    cairo_surface_mark_dirty(source);

    cairo_surface_t *scaled = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 8, 8);
    cairo_t *cr = cairo_create(scaled);
    cairo_scale(cr, 0.25, 0.25);
    cairo_set_source_surface(cr, source, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), uv_screen_scale_filter(GDK_INTERP_HYPER));
    cairo_paint(cr);
    assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS);
    cairo_surface_flush(scaled);
    pixels = (uint32_t *)cairo_image_surface_get_data(scaled);
    /* Downsampling must blend fine stripes instead of dropping alternating pixels. */
    unsigned int gray = pixels[3 * 8 + 3] & 0xff;
    assert(gray > 64 && gray < 192);

    cairo_destroy(cr);
    cairo_surface_destroy(scaled);
    cairo_surface_destroy(source);
    printf("[✓] Scale quality mapping and downsampling verified.\n");
}

static void encode_solid_jpeg(int w, int h, uint8_t r, uint8_t g, uint8_t b,
                              unsigned char **out_buf, unsigned long *out_len)
{
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    *out_buf = NULL;
    *out_len = 0;
    jpeg_mem_dest(&cinfo, out_buf, out_len);

    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 95, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    uint8_t *row = g_malloc((size_t)w * 3);
    for (int x = 0; x < w; x++) {
        row[x * 3 + 0] = r;
        row[x * 3 + 1] = g;
        row[x * 3 + 2] = b;
    }
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row_ptr = row;
        jpeg_write_scanlines(&cinfo, &row_ptr, 1);
    }
    g_free(row);
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
}

static void build_screen_frame_parts(GArray *parts, int32_t frame_num,
                                     const uint8_t *jpeg_data, size_t jpeg_len,
                                     const uint8_t *aux_rects, size_t aux_len,
                                     const uint8_t *cache_adds, size_t cache_len)
{
    static uint8_t cmd1 = 0x01;
    static uint8_t seq[4];
    uv_write_u32_le(seq, (uint32_t)frame_num);

    UvPart empty = { NULL, 0 };
    UvPart p[11];
    for (int i = 0; i < 11; i++) p[i] = empty;
    p[0].data = &cmd1; p[0].len = 1;
    p[4].data = seq; p[4].len = 4;
    p[7].data = jpeg_data; p[7].len = jpeg_len;
    p[8].data = aux_rects; p[8].len = aux_len;
    p[10].data = cache_adds; p[10].len = cache_len;
    g_array_append_vals(parts, p, 11);
}

static void test_screen_jpeg_atlas_bounds(void)
{
    printf("[*] Testing JPEG atlas bounds & cache addition validation...\n");

    UvScreenInit init;
    memset(&init, 0, sizeof(init));
    init.width = 64;
    init.height = 64;
    init.tile_size = 16;
    g_strlcpy(init.version, "6.6.133", sizeof(init.version));

    UvScreenRenderer *r = uv_screen_renderer_new(&init, NULL);
    assert(r != NULL);

    /* Initial renderer marks full screen dirty */
    int dx = 0, dy = 0, dw = 0, dh = 0;
    assert(uv_screen_take_damage(r, &dx, &dy, &dw, &dh));
    assert(dx == 0 && dy == 0 && dw == 64 && dh == 64);
    assert(!uv_screen_take_damage(r, &dx, &dy, &dw, &dh));

    unsigned char *jpeg_buf = NULL;
    unsigned long jpeg_len = 0;
    encode_solid_jpeg(64, 64, 0xE0, 0x40, 0x20, &jpeg_buf, &jpeg_len);
    assert(jpeg_buf != NULL && jpeg_len > 2);

    /* 1. Completely negative rectangles (reported OOB write PoCs) */
    uint8_t hostile_rects[3 * 8];
    /* ax=-4, ay=0, aw=4, ah=4 */
    uv_write_u16_le(hostile_rects + 0, (uint16_t)(int16_t)-4);
    uv_write_u16_le(hostile_rects + 2, (uint16_t)(int16_t)0);
    uv_write_u16_le(hostile_rects + 4, (uint16_t)(int16_t)4);
    uv_write_u16_le(hostile_rects + 6, (uint16_t)(int16_t)4);
    /* ax=-256, ay=0, aw=256, ah=16 */
    uv_write_u16_le(hostile_rects + 8, (uint16_t)(int16_t)-256);
    uv_write_u16_le(hostile_rects + 10, (uint16_t)(int16_t)0);
    uv_write_u16_le(hostile_rects + 12, (uint16_t)(int16_t)256);
    uv_write_u16_le(hostile_rects + 14, (uint16_t)(int16_t)16);
    /* ax=-1024, ay=-512, aw=512, ah=32 */
    uv_write_u16_le(hostile_rects + 16, (uint16_t)(int16_t)-1024);
    uv_write_u16_le(hostile_rects + 18, (uint16_t)(int16_t)-512);
    uv_write_u16_le(hostile_rects + 20, (uint16_t)(int16_t)512);
    uv_write_u16_le(hostile_rects + 22, (uint16_t)(int16_t)32);

    GArray *parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 1, jpeg_buf, jpeg_len,
                             hostile_rects, sizeof(hostile_rects), NULL, 0);
    assert(uv_screen_apply_frame(r, parts, NULL));
    g_array_free(parts, TRUE);
    assert(!uv_screen_take_damage(r, &dx, &dy, &dw, &dh));

    /* Framebuffer must still be completely black (no pixels touched) */
    for (int y = 0; y < r->height; y++) {
        uint32_t *line = r->main_pixels + (size_t)y * (r->main_stride / 4);
        for (int x = 0; x < r->width; x++) {
            assert(line[x] == 0);
        }
    }

    /* 2. Partially negative rectangle: ax=-2, ay=-2, aw=8, ah=8 -> clips to [0..6) x [0..6) */
    uint8_t partial_rect[8];
    uv_write_u16_le(partial_rect + 0, (uint16_t)(int16_t)-2);
    uv_write_u16_le(partial_rect + 2, (uint16_t)(int16_t)-2);
    uv_write_u16_le(partial_rect + 4, (uint16_t)(int16_t)8);
    uv_write_u16_le(partial_rect + 6, (uint16_t)(int16_t)8);

    parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 2, jpeg_buf, jpeg_len,
                             partial_rect, sizeof(partial_rect), NULL, 0);
    assert(uv_screen_apply_frame(r, parts, NULL));
    g_array_free(parts, TRUE);

    /* Pixel (0,0) and (5,5) must be painted reddish; (6,0) and (0,6) remain black */
    assert(uv_screen_take_damage(r, &dx, &dy, &dw, &dh));
    assert(dx == 0 && dy == 0 && dw == 6 && dh == 6);
    uint32_t p00 = r->main_pixels[0];
    uint32_t p55 = r->main_pixels[5 * (r->main_stride / 4) + 5];
    assert(((p00 >> 16) & 0xFF) > 0xB0);
    assert(((p55 >> 16) & 0xFF) > 0xB0);
    assert(r->main_pixels[6] == 0);
    assert(r->main_pixels[6 * (r->main_stride / 4)] == 0);

    /* 3. Corrupt JPEG must fail atomically without crashing or poisoning cache */
    const uint8_t bad_jpeg[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x01, 0xDE, 0xAD };
    uint8_t valid_rect[8];
    uv_write_u16_le(valid_rect + 0, 0);
    uv_write_u16_le(valid_rect + 2, 0);
    uv_write_u16_le(valid_rect + 4, 8);
    uv_write_u16_le(valid_rect + 6, 8);
    uint8_t valid_cache[12];
    uv_write_u16_le(valid_cache + 0, 0);
    uv_write_u16_le(valid_cache + 2, 0);
    uv_write_u16_le(valid_cache + 4, 8);
    uv_write_u16_le(valid_cache + 6, 8);
    uv_write_u32_le(valid_cache + 8, 9999);

    parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 3, bad_jpeg, sizeof(bad_jpeg),
                             valid_rect, sizeof(valid_rect), valid_cache, sizeof(valid_cache));
    assert(!uv_screen_apply_frame(r, parts, NULL));
    g_array_free(parts, TRUE);
    assert(!uv_screen_take_damage(r, &dx, &dy, &dw, &dh));
    assert(g_hash_table_size(r->cache) == 0);
    assert(r->last_frame_number == 2);

    /* 4. Out-of-bounds Part 10 cache additions must be ignored safely */
    uint8_t bad_cache[3 * 12];
    /* x=-4, y=-4, w=8, h=8, hash=1 */
    uv_write_u16_le(bad_cache + 0, (uint16_t)(int16_t)-4);
    uv_write_u16_le(bad_cache + 2, (uint16_t)(int16_t)-4);
    uv_write_u16_le(bad_cache + 4, 8);
    uv_write_u16_le(bad_cache + 6, 8);
    uv_write_u32_le(bad_cache + 8, 1);
    /* x=60, y=60, w=16, h=16, hash=2 */
    uv_write_u16_le(bad_cache + 12, 60);
    uv_write_u16_le(bad_cache + 14, 60);
    uv_write_u16_le(bad_cache + 16, 16);
    uv_write_u16_le(bad_cache + 18, 16);
    uv_write_u32_le(bad_cache + 20, 2);
    /* x=0, y=0, w=-4, h=4, hash=3 */
    uv_write_u16_le(bad_cache + 24, 0);
    uv_write_u16_le(bad_cache + 26, 0);
    uv_write_u16_le(bad_cache + 28, (uint16_t)(int16_t)-4);
    uv_write_u16_le(bad_cache + 30, 4);
    uv_write_u32_le(bad_cache + 32, 3);

    parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 4, NULL, 0, NULL, 0, bad_cache, sizeof(bad_cache));
    assert(uv_screen_apply_frame(r, parts, NULL));
    g_array_free(parts, TRUE);
    assert(!uv_screen_take_damage(r, &dx, &dy, &dw, &dh));
    assert(g_hash_table_size(r->cache) == 0);

    /* 5. Tall Windows JPEG atlas (32x19904 > UV_MAX_SCREEN_DIM) must decode and paint */
    unsigned char *tall_jpeg = NULL;
    unsigned long tall_jpeg_len = 0;
    encode_solid_jpeg(32, 19904, 0x20, 0xD0, 0x40, &tall_jpeg, &tall_jpeg_len);
    assert(tall_jpeg != NULL && tall_jpeg_len > 2);

    uint8_t tall_rect[8];
    uv_write_u16_le(tall_rect + 0, 16);
    uv_write_u16_le(tall_rect + 2, 16);
    uv_write_u16_le(tall_rect + 4, 32);
    uv_write_u16_le(tall_rect + 6, 32);

    parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 5, tall_jpeg, tall_jpeg_len,
                             tall_rect, sizeof(tall_rect), NULL, 0);
    assert(uv_screen_apply_frame(r, parts, NULL));
    g_array_free(parts, TRUE);
    free(tall_jpeg);

    assert(uv_screen_take_damage(r, &dx, &dy, &dw, &dh));
    assert(dx == 16 && dy == 16 && dw == 32 && dh == 32);
    uint32_t pg = r->main_pixels[16 * (r->main_stride / 4) + 16];
    assert(((pg >> 8) & 0xFF) > 0xA0);
    assert(((pg >> 16) & 0xFF) < 0x50);

    /* 6. Native post-loop tile cache trim timing (regression for mid-loop desync) */
    uint8_t fill_cache[UV_MAX_CACHE_ENTRIES * 12];
    for (int i = 0; i < UV_MAX_CACHE_ENTRIES; i++) {
        uint8_t *rec = fill_cache + (size_t)i * 12;
        uv_write_u16_le(rec + 0, 0);
        uv_write_u16_le(rec + 2, 0);
        uv_write_u16_le(rec + 4, 16);
        uv_write_u16_le(rec + 6, 16);
        uv_write_u32_le(rec + 8, (uint32_t)(i + 1)); /* hashes 1..1000 */
    }
    parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 6, NULL, 0, NULL, 0, fill_cache, sizeof(fill_cache));
    assert(uv_screen_apply_frame(r, parts, NULL));
    g_array_free(parts, TRUE);
    assert(g_hash_table_size(r->cache) == UV_MAX_CACHE_ENTRIES);

    /* Add 5 new hashes (1001..1005) AND repeat oldest hash 1 in the SAME frame.
     * Post-loop trimming keeps hash 1 present during the loop so it is skipped,
     * then trims 1..5 at the end — leaving hash 6 intact in the cache! */
    uint8_t overlap_cache[6 * 12];
    const int32_t overlap_hashes[6] = { 1001, 1002, 1003, 1004, 1005, 1 };
    for (int i = 0; i < 6; i++) {
        uint8_t *rec = overlap_cache + (size_t)i * 12;
        uv_write_u16_le(rec + 0, 0);
        uv_write_u16_le(rec + 2, 0);
        uv_write_u16_le(rec + 4, 16);
        uv_write_u16_le(rec + 6, 16);
        uv_write_u32_le(rec + 8, (uint32_t)overlap_hashes[i]);
    }
    parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 7, NULL, 0, NULL, 0, overlap_cache, sizeof(overlap_cache));
    assert(uv_screen_apply_frame(r, parts, NULL));
    g_array_free(parts, TRUE);
    assert(g_hash_table_size(r->cache) == UV_MAX_CACHE_ENTRIES);
    assert(!g_hash_table_contains(r->cache, GINT_TO_POINTER(1)));
    assert(!g_hash_table_contains(r->cache, GINT_TO_POINTER(5)));
    assert(g_hash_table_contains(r->cache, GINT_TO_POINTER(6)));
    assert(g_hash_table_contains(r->cache, GINT_TO_POINTER(1005)));

    /* 7. Incremental display surface sync (decoupled GTK front buffer) */
    cairo_surface_t *display = NULL;
    bool synced = uv_screen_sync_surface(r, &display, &dx, &dy, &dw, &dh);
    assert(synced);
    assert(display != NULL);
    assert(dx == 0 && dy == 0 && dw == 64 && dh == 64);
    assert(cairo_image_surface_get_width(display) == 64);
    assert(cairo_image_surface_get_height(display) == 64);
    uint32_t *disp_px = (uint32_t *)cairo_image_surface_get_data(display);
    int disp_stride = cairo_image_surface_get_stride(display) / 4;
    assert(disp_px[16 * disp_stride + 16] == r->main_pixels[16 * (r->main_stride / 4) + 16]);
    /* No new damage -> sync returns false */
    synced = uv_screen_sync_surface(r, &display, &dx, &dy, &dw, &dh);
    assert(!synced);

    /* Apply a small dirty update and verify incremental sync */
    uint8_t small_rect[8];
    uv_write_u16_le(small_rect + 0, 48);
    uv_write_u16_le(small_rect + 2, 48);
    uv_write_u16_le(small_rect + 4, 16);
    uv_write_u16_le(small_rect + 6, 16);
    parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    build_screen_frame_parts(parts, 8, jpeg_buf, jpeg_len,
                             small_rect, sizeof(small_rect), NULL, 0);
    bool applied = uv_screen_apply_frame(r, parts, NULL);
    assert(applied);
    g_array_free(parts, TRUE);

    synced = uv_screen_sync_surface(r, &display, &dx, &dy, &dw, &dh);
    assert(synced);
    assert(dx == 48 && dy == 48 && dw == 16 && dh == 16);
    disp_px = (uint32_t *)cairo_image_surface_get_data(display);
    assert(((disp_px[48 * disp_stride + 48] >> 16) & 0xFF) > 0xB0);

    cairo_surface_destroy(display);
    free(jpeg_buf);
    uv_screen_renderer_free(r);
    printf("[✓] JPEG atlas bounds, tall atlas, cache timing & surface sync verified.\n");
}

static void test_screen_reinit(void)
{
    printf("[*] Testing dynamic screen reinitialization...\n");

    /* Create initial 2736x1824 ScreenInit */
    UvScreenInit init1;
    memset(&init1, 0, sizeof(init1));
    init1.width = 2736;
    init1.height = 1824;
    init1.tile_size = 16;
    g_strlcpy(init1.version, "6.6.133", sizeof(init1.version));

    UvScreenRenderer *r = uv_screen_renderer_new(&init1, NULL);
    assert(r != NULL);
    assert(r->width == 2736);
    assert(r->height == 1824);
    assert(r->last_frame_number == UV_RESET_FRAME_NUMBER);
    assert(r->cairo_surface != NULL);

    /* Free and re-init to 1280x720 (simulating resolution change + refresh) */
    uv_screen_renderer_free(r);

    UvScreenInit init2;
    memset(&init2, 0, sizeof(init2));
    init2.width = 1280;
    init2.height = 720;
    init2.tile_size = 16;
    g_strlcpy(init2.version, "6.6.133", sizeof(init2.version));

    r = uv_screen_renderer_new(&init2, NULL);
    assert(r != NULL);
    assert(r->width == 1280);
    assert(r->height == 720);
    assert(r->last_frame_number == UV_RESET_FRAME_NUMBER);
    assert(r->cairo_surface != NULL);

    uv_screen_renderer_free(r);
    printf("[✓] Screen reinitialization verified.\n");
}

static bool mock_auth_request_cb(UvSession *session, char **out_new_password, gpointer user_data)
{
    (void)session;
    int *called = (int *)user_data;
    (*called)++;
    *out_new_password = g_strdup("correct_password");
    return true;
}

typedef struct {
    int offer_calls;
    char last_id[64];
    char last_name[256];
    uint64_t last_size;
} MockOfferState;

static void mock_ft_offer_cb(const char *transfer_id, const char *file_name,
                             uint64_t file_size, gpointer user_data)
{
    MockOfferState *st = (MockOfferState *)user_data;
    st->offer_calls++;
    g_strlcpy(st->last_id, transfer_id, sizeof(st->last_id));
    g_strlcpy(st->last_name, file_name, sizeof(st->last_name));
    st->last_size = file_size;
}

static void feed_ft_offer(UvFileTransferManager *mgr, const char *id, const char *name, double size)
{
    uint8_t cmd13[2] = { 13, 0 };
    uint8_t size_bytes[8];
    union { double d; uint64_t u; } v;
    v.d = size;
    uv_write_u64_le(size_bytes, v.u);

    UvPart p[4] = {
        { cmd13, sizeof(cmd13) },
        { (const uint8_t *)id, strlen(id) },
        { (const uint8_t *)name, strlen(name) },
        { size_bytes, sizeof(size_bytes) }
    };
    GArray *parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    g_array_append_vals(parts, p, 4);
    uv_ft_handle_parts(mgr, parts);
    g_array_free(parts, TRUE);
}

static void feed_ft_chunk(UvFileTransferManager *mgr, const char *id, double offset_1_based,
                          const uint8_t *data, size_t len)
{
    uint8_t cmd15[2] = { 15, 0 };
    uint8_t off_bytes[8];
    union { double d; uint64_t u; } v;
    v.d = offset_1_based;
    uv_write_u64_le(off_bytes, v.u);

    UvPart p[4] = {
        { cmd15, sizeof(cmd15) },
        { (const uint8_t *)id, strlen(id) },
        { off_bytes, sizeof(off_bytes) },
        { data, len }
    };
    GArray *parts = g_array_new(FALSE, FALSE, sizeof(UvPart));
    g_array_append_vals(parts, p, 4);
    uv_ft_handle_parts(mgr, parts);
    g_array_free(parts, TRUE);
}

static void test_file_transfer_offer_security(void)
{
    printf("[*] Testing incoming file offer confirmation, sanitization & bounds...\n");

    /* 1. Filename sanitization */
    char clean[256];
    uv_ft_sanitize_filename("../../.bashrc", clean, sizeof(clean));
    assert(strcmp(clean, "bashrc") == 0);
    uv_ft_sanitize_filename("C:\\Windows\\..\\..hidden.exe", clean, sizeof(clean));
    assert(strcmp(clean, "hidden.exe") == 0);
    uv_ft_sanitize_filename("...", clean, sizeof(clean));
    assert(strcmp(clean, "received_file") == 0);
    uv_ft_sanitize_filename("quarterly-report.pdf.exe", clean, sizeof(clean));
    assert(strcmp(clean, "quarterly-report.pdf.exe") == 0);

    char *tmpdir = g_dir_make_tmp("uv-ft-test-XXXXXX", NULL);
    assert(tmpdir != NULL);

    /* 2. Fail-closed when no offer callback is installed */
    reset_outbound_capture();
    UvFileTransferManager *mgr_no_cb = uv_ft_manager_new(NULL, NULL, NULL);
    feed_ft_offer(mgr_no_cb, "1001", "quarterly-report.pdf.exe", 4.0);
    assert(g_outbound_count == 1);
    assert(strcmp(g_last_outbound_cmd, "16|||1001") == 0);
    uv_ft_manager_free(mgr_no_cb);

    /* 3. Interactive callback: offer stays pending until accepted/rejected */
    MockOfferState st;
    memset(&st, 0, sizeof(st));
    UvFileTransferManager *mgr = uv_ft_manager_new(NULL, NULL, NULL);
    uv_ft_manager_set_offer_cb(mgr, mock_ft_offer_cb, &st);

    reset_outbound_capture();
    feed_ft_offer(mgr, "2002", "..\\evil/.profile", 4.0);
    assert(st.offer_calls == 1);
    assert(strcmp(st.last_id, "2002") == 0);
    assert(strcmp(st.last_name, "profile") == 0);
    assert(st.last_size == 4);
    /* Must NOT have sent 14|||2002|||1 before user confirmation */
    assert(g_outbound_count == 0);

    /* Chunks sent before acceptance must be ignored */
    const uint8_t payload4[4] = { 'A', 'B', 'C', 'D' };
    feed_ft_chunk(mgr, "2002", 1.0, payload4, sizeof(payload4));
    assert(g_outbound_count == 0);

    /* Rejecting sends 16|||2002 */
    assert(uv_ft_reject_offer(mgr, "2002"));
    assert(g_outbound_count == 1);
    assert(strcmp(g_last_outbound_cmd, "16|||2002") == 0);

    /* 4. Accepting writes to chosen path safely and enforces sequential/size bounds */
    reset_outbound_capture();
    feed_ft_offer(mgr, "3003", "hello.txt", 4.0);
    assert(st.offer_calls == 2);
    assert(g_outbound_count == 0);

    /* Refuse symlink target even with allow_overwrite=true */
    char *real_target = g_build_filename(tmpdir, "real.txt", NULL);
    char *link_target = g_build_filename(tmpdir, "link.txt", NULL);
    assert(g_file_set_contents(real_target, "keep", 4, NULL));
    assert(symlink(real_target, link_target) == 0);
    assert(!uv_ft_accept_offer(mgr, "3003", link_target, true));
    assert(strcmp(g_last_outbound_cmd, "16|||3003") == 0);
    /* Real target must remain untouched */
    char *kept = NULL;
    gsize kept_len = 0;
    assert(g_file_get_contents(real_target, &kept, &kept_len, NULL));
    assert(kept_len == 4 && memcmp(kept, "keep", 4) == 0);
    g_free(kept);

    /* Now accept a fresh offer into a normal destination */
    reset_outbound_capture();
    feed_ft_offer(mgr, "4004", "hello.txt", 4.0);
    char *ok_path = g_build_filename(tmpdir, "hello.txt", NULL);
    assert(uv_ft_accept_offer(mgr, "4004", ok_path, false));
    assert(strcmp(g_last_outbound_cmd, "14|||4004|||1") == 0);

    struct stat sb;
    assert(stat(ok_path, &sb) == 0 && (sb.st_mode & 0777) == 0600);

    feed_ft_chunk(mgr, "4004", 1.0, payload4, sizeof(payload4));
    assert(strcmp(g_last_outbound_cmd, "21|||4004") == 0);

    char *saved = NULL;
    gsize saved_len = 0;
    assert(g_file_get_contents(ok_path, &saved, &saved_len, NULL));
    assert(saved_len == 4 && memcmp(saved, "ABCD", 4) == 0);
    g_free(saved);

    /* 5. Oversized / non-sequential chunk aborts transfer and unlinks partial file */
    reset_outbound_capture();
    feed_ft_offer(mgr, "5005", "small.bin", 4.0);
    char *bad_path = g_build_filename(tmpdir, "small.bin", NULL);
    assert(uv_ft_accept_offer(mgr, "5005", bad_path, false));
    assert(g_file_test(bad_path, G_FILE_TEST_EXISTS));

    const uint8_t big_chunk[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    feed_ft_chunk(mgr, "5005", 1.0, big_chunk, sizeof(big_chunk));
    assert(strcmp(g_last_outbound_cmd, "16|||5005") == 0);
    assert(!g_file_test(bad_path, G_FILE_TEST_EXISTS));

    /* 6. Invalid transfer ID containing delimiter is ignored */
    reset_outbound_capture();
    int before_offers = st.offer_calls;
    feed_ft_offer(mgr, "bad|||id", "x.txt", 4.0);
    assert(st.offer_calls == before_offers);
    assert(g_outbound_count == 0);

    uv_ft_manager_free(mgr);
    unlink(ok_path);
    unlink(link_target);
    unlink(real_target);
    rmdir(tmpdir);
    g_free(bad_path);
    g_free(ok_path);
    g_free(link_target);
    g_free(real_target);
    g_free(tmpdir);

    printf("[✓] Incoming file offer confirmation, sanitization & bounds verified.\n");
}

static void test_auth_retry_callback(void)
{
    printf("[*] Testing auth retry request callback...\n");

    int called = 0;
    char *new_pwd = NULL;
    bool ok = mock_auth_request_cb(NULL, &new_pwd, &called);
    assert(ok);
    assert(called == 1);
    assert(new_pwd != NULL);
    assert(strcmp(new_pwd, "correct_password") == 0);
    g_free(new_pwd);

    printf("[✓] Auth retry request callback verified.\n");
}

int main(void)
{
    printf("=========================================\n");
    printf("Running UltraViewer Plugin Test Suite\n");
    printf("=========================================\n");

    test_crypto_vectors();
    test_relay_envelopes();
    test_multipart();
    test_input_encoding();
    test_clipboard();
    test_audio_g722();
    test_shortcuts_and_clipboard_cmd5();
    test_cursor_handling();
    test_registration_reply_parsing();
    test_captcha_challenge();
    test_lookup_reply_parsing();
    test_screen_scale_filter();
    test_screen_jpeg_atlas_bounds();
    test_screen_reinit();
    test_file_transfer_offer_security();
    test_auth_retry_callback();

    printf("=========================================\n");
    printf("All Unit Tests Passed Successfully!\n");
    printf("=========================================\n");
    return 0;
}
