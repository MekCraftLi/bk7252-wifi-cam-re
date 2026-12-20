/* Minimal Disassembly-Free Field Base entry point (BK7252N FreeRTOS SDK).
 * Scope: Wi-Fi (STA -> SoftAP fallback) + RPC v1 (UART1/TCP/UDP) +
 *        SRAM ring log + crash snapshot + Safe Mode + compressed RBL OTA.
 * BLE is intentionally disabled via -Wl,-wrap,ble_entry. */
#include <stdint.h>
#include "include.h"
#include "rtos_pub.h"
#include "error.h"
#include "gpio_pub.h"
#include "uart_pub.h"
#include "start_type_pub.h"

#include "bk_boot_guard.h"
#include "bk_config.h"
#include "bk_fault_hook.h"
#include "bk_log_sink.h"
#include "bk_ota_mgr.h"
#include "bk_storage_layout.h"
#include "bk_wifi_mgr.h"
#include "rpc_dispatch.h"

extern void bk_reboot(void);
extern void bk_wdg_reload(void);
extern void rpc_uart1_task(void *arg);
extern void rpc_tcp_task(void *arg);
extern void rpc_udp_task(void *arg);

beken_mutex_t g_rpc_dispatch_mutex = NULL;

/* SDK demo CLI intentionally disabled. */
int cli_init(void)
{
    return 0;
}

/* Disable BLE 5.2 runtime task cleanly via -Wl,-wrap,ble_entry. */
void __wrap_ble_entry(void)
{
    bk_log_sink_printf(BK_LOG_INFO, "[ble] disabled in minimal OTA+Wi-Fi base\r\n");
}

static int sample_gpio12_pressed(void)
{
    int low_hits = 0;
    int i;
    bk_gpio_config_input_pup(GPIO12);
    for (i = 0; i < 5; i++) {
        if (bk_gpio_input(GPIO12) == 0)
            low_hits++;
        rtos_delay_milliseconds(15);
    }
    return (low_hits >= 4) ? 1 : 0;
}

static void bkr1_supervisor_thread(void *arg)
{
    uint32_t boot_ms = rtos_get_time();
    uint32_t last_ip_log = 0;
    int confirmed = 0;
    (void)arg;

    bk_wifi_mgr_start();

    rtos_create_thread(NULL, BEKEN_APPLICATION_PRIORITY,
                       "rpc_uart", rpc_uart1_task, 3072, (beken_thread_arg_t)0);
    rtos_create_thread(NULL, BEKEN_APPLICATION_PRIORITY,
                       "rpc_tcp", rpc_tcp_task, 6144, (beken_thread_arg_t)0);
    rtos_create_thread(NULL, BEKEN_APPLICATION_PRIORITY,
                       "rpc_udp", rpc_udp_task, 2560, (beken_thread_arg_t)0);

    for (;;) {
        bk_wifi_mgr_poll();

        /* Periodic status line while UART mirror is active (stops once RPC takes over). */
        if (rtos_get_time() - last_ip_log >= 5000u) {
            bk_wifi_status_t ws;
            last_ip_log = rtos_get_time();
            bk_wifi_mgr_get_status(&ws);
            bk_log_sink_printf(BK_LOG_INFO,
                               "[sup] ver=%s safe=%d mode=%u conn=%u rssi=%d ip=%s heap=%lu\r\n",
                               BK_FW_VERSION, bk_boot_guard_is_safe_mode(),
                               ws.mode, ws.connected, (int)ws.rssi, ws.ip,
                               (unsigned long)xPortGetFreeHeapSize());
        }

        if (!confirmed && bk_wifi_mgr_is_ready() &&
            (rtos_get_time() - boot_ms) >= 15000u) {
            bk_boot_guard_confirm_healthy();
            confirmed = 1;
            bk_log_sink_printf(BK_LOG_INFO, "[guard] boot confirmed healthy\r\n");
        }

        if (rpc_dispatch_take_pending_reboot()) {
            bk_log_sink_printf(BK_LOG_INFO, "[sys] rebooting in 500ms...\r\n");
            rtos_delay_milliseconds(500);
            bk_reboot();
        }

        rtos_delay_milliseconds(200);
    }
}

void user_main(void)
{
    bk_crash_record_t crec;
    uint32_t reset_reason = 0;
    int has_crash = 0;
    int gpio12 = 0;
    int cfg_rc;

    rtos_init_mutex(&g_rpc_dispatch_mutex);

    cfg_rc = bk_config_load();
    bk_log_sink_init(bk_config_get()->log_level, bk_config_get()->uart_mirror);

    reset_reason = *(volatile uint32_t *)START_TYPE_ADDR;
    has_crash = (bk_fault_load(&crec) == 0);
    gpio12 = sample_gpio12_pressed();

    bk_ota_init();
    bk_boot_guard_early_init(gpio12, reset_reason, has_crash);

    bk_log_sink_printf(BK_LOG_INFO,
                       "\r\n[bkr1] Minimal Field Base %s | cfg=%s | safe=%d | fail_cnt=%u | crash=%d | rst=0x%08lx\r\n",
                       BK_FW_VERSION,
                       (cfg_rc == 0) ? "flash" : "defaults",
                       bk_boot_guard_is_safe_mode(),
                       (unsigned)bk_boot_guard_get_state()->fail_cnt,
                       has_crash,
                       (unsigned long)reset_reason);

    rtos_create_thread(NULL, BEKEN_APPLICATION_PRIORITY,
                       "bkr1_sup", bkr1_supervisor_thread, 3072, (beken_thread_arg_t)0);
}
