#include "rpc_dispatch.h"
#include "bk_boot_guard.h"
#include "bk_config.h"
#include "bk_fault_hook.h"
#include "bk_log_sink.h"
#include "bk_ota_mgr.h"
#include "bk_storage_layout.h"
#include "bk_wifi_mgr.h"
#include <string.h>

#ifndef BK_HOST_TEST
#include "include.h"
#include "rtos_pub.h"
#include "arm_arch.h"
extern void bk_reboot(void);
static uint32_t now_ms(void) { return rtos_get_time(); }
static uint32_t free_heap_bytes(void) { return (uint32_t)xPortGetFreeHeapSize(); }
#else
static uint32_t s_fake_ms = 1000;
static uint32_t now_ms(void) { return s_fake_ms++; }
static uint32_t free_heap_bytes(void) { return 128000u; }
#endif

static volatile int s_pending_reboot = 0;
static uint32_t s_evt_seq = 1u;
static uint32_t s_nonce_seed = 0x5A3C9617u;
static uint8_t s_tx_frame[RPC_MAX_FRAME_SIZE];
static uint8_t s_log_data_buf[RPC_MAX_PAYLOAD - RPC_CHUNK_HEADER_SIZE];
static uint8_t s_log_chunk_pl[RPC_MAX_PAYLOAD];
static uint8_t s_resp_buf[256];

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t next_nonce(void)
{
    s_nonce_seed ^= now_ms() + 0x9E3779B9u;
    s_nonce_seed ^= (s_nonce_seed << 13);
    s_nonce_seed ^= (s_nonce_seed >> 17);
    s_nonce_seed ^= (s_nonce_seed << 5);
    return s_nonce_seed ? s_nonce_seed : 0x12345678u;
}

static int ct_eq16(const uint8_t a[16], const uint8_t b[16])
{
    uint8_t d = 0;
    unsigned i;
    for (i = 0; i < 16u; i++)
        d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

static int send_resp(rpc_session_t *sess, uint16_t cmd, uint16_t status,
                     uint32_t seq, const uint8_t *payload, uint16_t plen)
{
    size_t flen = 0;
    if (!sess || !sess->send)
        return -1;
    if (rpc_frame_encode(RPC_TYPE_RESP, cmd, status, seq,
                         payload, plen, NULL, 0, 0,
                         s_tx_frame, sizeof(s_tx_frame), &flen) != RPC_OK)
        return -1;
    return sess->send(sess->send_ctx, s_tx_frame, flen);
}

static int send_event(rpc_session_t *sess, uint16_t evt_id,
                      const uint8_t *payload, uint16_t plen)
{
    size_t flen = 0;
    if (!sess || !sess->send)
        return -1;
    if (rpc_frame_encode(RPC_TYPE_EVENT, evt_id, 0, s_evt_seq++,
                         payload, plen, NULL, 0, 0,
                         s_tx_frame, sizeof(s_tx_frame), &flen) != RPC_OK)
        return -1;
    return sess->send(sess->send_ctx, s_tx_frame, flen);
}

static int cmd_is_dangerous(uint16_t cmd)
{
    switch (cmd) {
    case RPC_CMD_REBOOT:
    case RPC_CMD_FACTORY_RESET:
    case RPC_CMD_OTA_BEGIN:
    case RPC_CMD_OTA_CHUNK:
    case RPC_CMD_OTA_COMMIT:
    case RPC_CMD_CFG_SET:
    case RPC_CMD_CFG_SAVE:
        return 1;
    default:
        return 0;
    }
}

static int cmd_needs_dangerous_ack(uint16_t cmd)
{
    return (cmd == RPC_CMD_REBOOT ||
            cmd == RPC_CMD_OTA_BEGIN ||
            cmd == RPC_CMD_OTA_COMMIT);
}

static int peek_addr_allowed(uint32_t addr)
{
    if ((addr & 3u) != 0u)
        return 0;
    /* Allowlisted read-only system/peripheral windows (BK7252N). */
    if (addr >= 0x00800000u && addr < 0x00804000u) return 1; /* SCTRL/ICU/GPIO/UART/I2C/PWM/SARADC/SDIO */
    if (addr >= 0x00809000u && addr < 0x00809400u) return 1; /* GDMA */
    if (addr >= 0x00A03000u && addr < 0x00A04200u) return 1; /* EJPEG / YUV_BUF */
    return 0;
}

void rpc_session_init(rpc_session_t *sess, const char *name, int is_network,
                      rpc_send_fn send, void *send_ctx)
{
    memset(sess, 0, sizeof(*sess));
    sess->transport_name = name ? name : "unknown";
    sess->is_network = is_network ? 1 : 0;
    sess->session_nonce = next_nonce();
    sess->send = send;
    sess->send_ctx = send_ctx;
}

int rpc_dispatch_take_pending_reboot(void)
{
    if (s_pending_reboot) {
        s_pending_reboot = 0;
        return 1;
    }
    return 0;
}

static int verify_auth_if_required(rpc_session_t *sess, const uint8_t *raw_frame,
                                   const rpc_frame_view_t *view)
{
    bk_config_t *cfg = bk_config_get();
    uint8_t expect[RPC_AUTH_TAG_SIZE];
    int needs_auth = (cfg->auth_required && cfg->auth_key_len >= 16u &&
                      (sess->is_network || (view->flags & RPC_FLAG_AUTH)));

    if (!needs_auth) {
        /* Still verify tag if client chose to attach one and key exists. */
        if ((view->flags & RPC_FLAG_AUTH) && cfg->auth_key_len >= 16u) {
            if (rpc_auth_tag_compute(cfg->auth_key, cfg->auth_key_len,
                                     sess->session_nonce, raw_frame,
                                     RPC_HEADER_SIZE + view->payload_len, expect) != RPC_OK)
                return RPC_ERR_AUTH_FAIL;
            if (!ct_eq16(expect, view->auth_tag))
                return RPC_ERR_AUTH_FAIL;
        }
        return RPC_OK;
    }

    if (view->cmd == RPC_CMD_PING || view->cmd == RPC_CMD_SYS_INFO ||
        view->cmd == RPC_CMD_GET_NONCE || view->cmd == RPC_CMD_AUTH_LOGIN)
        return RPC_OK;

    if (!cmd_is_dangerous(view->cmd) && view->cmd != RPC_CMD_LOG_PULL &&
        view->cmd != RPC_CMD_CRASH_GET && view->cmd != RPC_CMD_CRASH_CLEAR &&
        view->cmd != RPC_CMD_MEM_PEEK)
        return RPC_OK;

    if (!(view->flags & RPC_FLAG_AUTH) || !view->auth_tag)
        return RPC_ERR_AUTH_REQUIRED;

    if (view->seq <= sess->last_auth_seq)
        return RPC_ERR_AUTH_FAIL;

    if (rpc_auth_tag_compute(cfg->auth_key, cfg->auth_key_len,
                             sess->session_nonce, raw_frame,
                             RPC_HEADER_SIZE + view->payload_len, expect) != RPC_OK)
        return RPC_ERR_AUTH_FAIL;
    if (!ct_eq16(expect, view->auth_tag))
        return RPC_ERR_AUTH_FAIL;

    sess->last_auth_seq = view->seq;
    return RPC_OK;
}

static uint32_t crc32_step(uint32_t crc, const uint8_t *data, size_t len)
{
    size_t i, b;
    for (i = 0; i < len; i++) {
        crc ^= data[i];
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc;
}

static void handle_log_pull(rpc_session_t *sess, const rpc_frame_view_t *view)
{
    uint32_t req_off = 0, req_max = BK_LOG_RING_SIZE;
    uint32_t total = 0, sent = 0, obj_crc = 0xFFFFFFFFu;
    uint32_t stream_id = now_ms() ^ (view->seq << 8);
    uint8_t resp[12];
    uint16_t pl_len = 0;
    size_t flen = 0;

    if (view->payload_len >= 4u)
        req_off = rd32(view->payload);
    if (view->payload_len >= 8u) {
        uint32_t m = rd32(view->payload + 4);
        if (m > 0u && m < req_max)
            req_max = m;
    }

    (void)bk_log_sink_read(0, s_log_data_buf, 1, &total);
    if (req_off > total)
        req_off = total;
    if (total - req_off > req_max)
        total = req_off + req_max;

    wr32(resp + 0, stream_id);
    wr32(resp + 4, total - req_off);
    wr32(resp + 8, req_off);
    send_resp(sess, view->cmd, RPC_OK, view->seq, resp, sizeof(resp));

    while (req_off + sent < total) {
        uint32_t avail = total - (req_off + sent);
        uint16_t take = (avail > sizeof(s_log_data_buf)) ? (uint16_t)sizeof(s_log_data_buf) : (uint16_t)avail;
        size_t got = bk_log_sink_read(req_off + sent, s_log_data_buf, take, NULL);
        uint8_t cflags = 0;
        if (got == 0u)
            break;
        if (sent == 0u)
            cflags |= RPC_CHUNK_FLAG_SOF;
        if (req_off + sent + got >= total)
            cflags |= RPC_CHUNK_FLAG_EOF;
        obj_crc = crc32_step(obj_crc, s_log_data_buf, got);
        if (rpc_chunk_encode_payload(stream_id, total - req_off, sent, cflags,
                                     s_log_data_buf, (uint16_t)got,
                                     s_log_chunk_pl, sizeof(s_log_chunk_pl), &pl_len) == RPC_OK &&
            rpc_frame_encode(RPC_TYPE_CHUNK, view->cmd, 0, view->seq,
                             s_log_chunk_pl, pl_len, NULL, 0, 0,
                             s_tx_frame, sizeof(s_tx_frame), &flen) == RPC_OK) {
            sess->send(sess->send_ctx, s_tx_frame, flen);
        }
        sent += (uint32_t)got;
    }

    {
        uint8_t evt[16];
        wr32(evt + 0, stream_id);
        wr32(evt + 4, sent);
        wr32(evt + 8, obj_crc ^ 0xFFFFFFFFu);
        wr16(evt + 12, RPC_OK);
        wr16(evt + 14, 0u);
        send_event(sess, RPC_EVT_TRANSFER_DONE, evt, sizeof(evt));
    }
}

void rpc_dispatch_frame(rpc_session_t *sess, const uint8_t *raw_frame,
                        const rpc_frame_view_t *view)
{
    uint8_t *resp = s_resp_buf;
    int rc;

    if (!sess || !raw_frame || !view)
        return;
    if (view->type != RPC_TYPE_REQ && view->type != RPC_TYPE_CHUNK)
        return;

    bk_fault_set_last_cmd(view->cmd, now_ms());

    rc = verify_auth_if_required(sess, raw_frame, view);
    if (rc != RPC_OK) {
        send_resp(sess, view->cmd, (uint16_t)rc, view->seq, NULL, 0);
        return;
    }

    if (cmd_needs_dangerous_ack(view->cmd) &&
        !(view->flags & RPC_FLAG_DANGEROUS_ACK)) {
        send_resp(sess, view->cmd, RPC_ERR_FORBIDDEN_DANGEROUS, view->seq, NULL, 0);
        return;
    }

    /* Once per session, notify host if an uncleared crash record exists. */
    if (!sess->crash_reported && view->cmd == RPC_CMD_PING) {
        bk_crash_record_t crec;
        sess->crash_reported = 1;
        if (bk_fault_load(&crec) == 0) {
            uint8_t ev[12];
            wr16(ev + 0, crec.exc_type);
            wr16(ev + 2, crec.last_cmd);
            wr32(ev + 4, crec.pc);
            wr32(ev + 8, crec.lr);
            send_event(sess, RPC_EVT_CRASH_DETECTED, ev, sizeof(ev));
        }
    }

    switch (view->cmd) {
    case RPC_CMD_PING:
        wr32(resp, now_ms());
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 4);
        break;

    case RPC_CMD_HEARTBEAT:
        wr32(resp, now_ms());
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 4);
        break;

    case RPC_CMD_GET_NONCE:
        sess->session_nonce = next_nonce();
        sess->last_auth_seq = 0;
        sess->authed = 0;
        wr32(resp, sess->session_nonce);
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 4);
        break;

    case RPC_CMD_AUTH_LOGIN: {
        bk_config_t *cfg = bk_config_get();
        if (cfg->auth_key_len < 16u) {
            sess->authed = 1;
            send_resp(sess, view->cmd, RPC_OK, view->seq, NULL, 0);
            break;
        }
        if (!(view->flags & RPC_FLAG_AUTH) || !view->auth_tag) {
            send_resp(sess, view->cmd, RPC_ERR_AUTH_REQUIRED, view->seq, NULL, 0);
            break;
        }
        {
            uint8_t expect[RPC_AUTH_TAG_SIZE];
            if (rpc_auth_tag_compute(cfg->auth_key, cfg->auth_key_len,
                                     sess->session_nonce, raw_frame,
                                     RPC_HEADER_SIZE + view->payload_len, expect) != RPC_OK ||
                !ct_eq16(expect, view->auth_tag)) {
                send_resp(sess, view->cmd, RPC_ERR_AUTH_FAIL, view->seq, NULL, 0);
                break;
            }
        }
        sess->authed = 1;
        sess->last_auth_seq = view->seq;
        send_resp(sess, view->cmd, RPC_OK, view->seq, NULL, 0);
        break;
    }

    case RPC_CMD_SYS_INFO: {
        const bk_boot_state_t *bs = bk_boot_guard_get_state();
        bk_config_t *cfg = bk_config_get();
        bk_wifi_status_t ws;
        memset(&ws, 0, sizeof(ws));
#ifndef BK_HOST_TEST
        bk_wifi_mgr_get_status(&ws);
#endif
        memset(resp, 0, 76);
        {
            size_t vn = strlen(BK_FW_VERSION);
            if (vn > 23u) vn = 23u;
            memcpy(resp + 0, BK_FW_VERSION, vn);
        }
        wr32(resp + 24, now_ms());
        wr32(resp + 28, bs->last_reset_reason);
        wr16(resp + 32, bs->fail_cnt);
        resp[34] = (uint8_t)bk_boot_guard_is_safe_mode();
        resp[35] = (uint8_t)bs->ota_state;
        resp[36] = ws.mode;
        resp[37] = ws.connected;
        resp[38] = (uint8_t)ws.rssi;
        resp[39] = (uint8_t)(cfg->auth_required ? 1u : 0u);
        {
            size_t ipn = strlen(ws.ip);
            if (ipn > 15u) ipn = 15u;
            memcpy(resp + 40, ws.ip, ipn);
        }
        memcpy(resp + 56, ws.mac, 6);
        wr16(resp + 62, cfg->rpc_port);
        wr32(resp + 64, bs->safe_mode_flags);
        wr32(resp + 68, free_heap_bytes());
        wr32(resp + 72, BK_OTA_DL_SIZE);
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 76);
        break;
    }

    case RPC_CMD_REBOOT:
        send_resp(sess, view->cmd, RPC_OK, view->seq, NULL, 0);
        s_pending_reboot = 1;
        break;

    case RPC_CMD_CFG_GET: {
        size_t olen = 0;
        if (view->payload_len < 1u) {
            send_resp(sess, view->cmd, RPC_ERR_BAD_LEN, view->seq, NULL, 0);
            break;
        }
        rc = bk_config_get_kv(view->payload[0], resp + 1, sizeof(s_resp_buf) - 1, &olen);
        if (rc != 0) {
            send_resp(sess, view->cmd, (uint16_t)((rc == -4) ? RPC_ERR_AUTH_FAIL : RPC_ERR_BAD_ARG),
                      view->seq, NULL, 0);
            break;
        }
        resp[0] = view->payload[0];
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, (uint16_t)(1u + olen));
        break;
    }

    case RPC_CMD_CFG_SET:
        if (view->payload_len < 1u) {
            send_resp(sess, view->cmd, RPC_ERR_BAD_LEN, view->seq, NULL, 0);
            break;
        }
        rc = bk_config_set_kv(view->payload[0], view->payload + 1, (size_t)(view->payload_len - 1u));
        if (rc != 0) {
            send_resp(sess, view->cmd, RPC_ERR_BAD_ARG, view->seq, NULL, 0);
            break;
        }
        if (view->payload[0] == BK_CFG_KEY_LOG_LEVEL)
            bk_log_sink_set_level(bk_config_get()->log_level);
        if (view->payload[0] == BK_CFG_KEY_UART_MIRROR)
            bk_log_sink_set_uart_mirror(bk_config_get()->uart_mirror);
        send_resp(sess, view->cmd, RPC_OK, view->seq, NULL, 0);
        break;

    case RPC_CMD_CFG_SAVE:
        rc = bk_config_save();
        send_resp(sess, view->cmd, (rc == 0) ? RPC_OK : RPC_ERR_FS, view->seq, NULL, 0);
        break;

    case RPC_CMD_LOG_SET_LEVEL:
        if (view->payload_len != 1u || view->payload[0] > BK_LOG_DEBUG) {
            send_resp(sess, view->cmd, RPC_ERR_BAD_ARG, view->seq, NULL, 0);
            break;
        }
        bk_log_sink_set_level(view->payload[0]);
        send_resp(sess, view->cmd, RPC_OK, view->seq, NULL, 0);
        break;

    case RPC_CMD_LOG_PULL:
        handle_log_pull(sess, view);
        break;

    case RPC_CMD_STATS_GET: {
        const bk_boot_state_t *bs = bk_boot_guard_get_state();
        uint32_t log_used = 0;
        uint8_t dummy;
        (void)bk_log_sink_read(0, &dummy, 1, &log_used);
        wr32(resp + 0, now_ms());
        wr32(resp + 4, bs->last_reset_reason);
        wr32(resp + 8, free_heap_bytes());
        wr32(resp + 12, log_used);
        wr32(resp + 16, bk_log_sink_dropped());
        wr16(resp + 20, bs->fail_cnt);
        wr16(resp + 22, (uint16_t)bk_boot_guard_is_safe_mode());
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 24);
        break;
    }

    case RPC_CMD_CRASH_GET: {
        bk_crash_record_t crec;
        rc = bk_fault_load(&crec);
        if (rc != 0) {
            send_resp(sess, view->cmd, RPC_OK, view->seq, NULL, 0); /* empty = no crash */
            break;
        }
        send_resp(sess, view->cmd, RPC_OK, view->seq, (const uint8_t *)&crec, sizeof(crec));
        break;
    }

    case RPC_CMD_CRASH_CLEAR:
        rc = bk_fault_clear();
        send_resp(sess, view->cmd, (rc == 0) ? RPC_OK : RPC_ERR_FS, view->seq, NULL, 0);
        break;

    case RPC_CMD_MEM_PEEK: {
        uint32_t addr, val = 0;
        if (view->payload_len != 4u) {
            send_resp(sess, view->cmd, RPC_ERR_BAD_LEN, view->seq, NULL, 0);
            break;
        }
        addr = rd32(view->payload);
        if (!peek_addr_allowed(addr)) {
            send_resp(sess, view->cmd, RPC_ERR_ADDR_NOT_ALLOWED, view->seq, NULL, 0);
            break;
        }
#ifndef BK_HOST_TEST
        val = *(volatile uint32_t *)addr;
#else
        val = addr ^ 0xA5A55A5Au;
#endif
        wr32(resp + 0, addr);
        wr32(resp + 4, val);
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 8);
        break;
    }

    case RPC_CMD_OTA_BEGIN: {
        uint32_t total_len;
        const uint8_t *sha = NULL;
        if (view->payload_len < 4u) {
            send_resp(sess, view->cmd, RPC_ERR_BAD_LEN, view->seq, NULL, 0);
            break;
        }
        total_len = rd32(view->payload);
        if (view->payload_len >= 36u)
            sha = view->payload + 4;
        rc = bk_ota_begin(total_len, sha);
        wr32(resp + 0, total_len);
        wr32(resp + 4, BK_OTA_DL_SIZE);
        send_resp(sess, view->cmd, (uint16_t)rc, view->seq, resp, 8);
        break;
    }

    case RPC_CMD_OTA_CHUNK: {
        rpc_chunk_view_t cv;
        bk_ota_status_t st;
        rc = rpc_chunk_decode(view->payload, view->payload_len, &cv);
        if (rc != RPC_OK) {
            send_resp(sess, view->cmd, (uint16_t)rc, view->seq, NULL, 0);
            break;
        }
        rc = bk_ota_write_chunk(cv.offset, cv.data, cv.chunk_len);
        bk_ota_get_status(&st);
        wr32(resp + 0, cv.offset);
        wr32(resp + 4, st.bytes_written);
        send_resp(sess, view->cmd, (uint16_t)rc, view->seq, resp, 8);
        break;
    }

    case RPC_CMD_OTA_COMMIT: {
        char ver[24];
        memset(ver, 0, sizeof(ver));
        rc = bk_ota_commit(ver);
        if (rc == RPC_OK) {
            memcpy(resp, ver, 24);
            send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 24);
            s_pending_reboot = 1;
        } else {
            bk_ota_status_t st;
            bk_ota_get_status(&st);
            wr32(resp, st.last_err);
            send_resp(sess, view->cmd, (uint16_t)rc, view->seq, resp, 4);
        }
        break;
    }

    case RPC_CMD_OTA_ABORT:
        rc = bk_ota_abort();
        send_resp(sess, view->cmd, (uint16_t)rc, view->seq, NULL, 0);
        break;

    case RPC_CMD_OTA_STATUS: {
        bk_ota_status_t st;
        const bk_boot_state_t *bs = bk_boot_guard_get_state();
        bk_ota_get_status(&st);
        memset(resp, 0, 44);
        resp[0] = st.state;
        resp[1] = (uint8_t)bs->ota_state;
        resp[2] = (uint8_t)bk_boot_guard_is_safe_mode();
        resp[3] = 0;
        wr32(resp + 4, st.total_len);
        wr32(resp + 8, st.bytes_written);
        wr32(resp + 12, st.last_err);
        wr32(resp + 16, BK_OTA_DL_SIZE);
        {
            const char *vs = bs->pending_ver[0] ? bs->pending_ver : BK_FW_VERSION;
            size_t vn = strlen(vs);
            if (vn > 23u) vn = 23u;
            memcpy(resp + 20, vs, vn);
        }
        send_resp(sess, view->cmd, RPC_OK, view->seq, resp, 44);
        break;
    }

    default:
        send_resp(sess, view->cmd, RPC_ERR_UNSUPPORTED, view->seq, NULL, 0);
        break;
    }
}
