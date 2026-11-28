#include "sdkconfig.h"
#include "connection_status.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "lte_diagnostic.h"
#include "modem.h"
#include "modem_lifecycle.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ota_boot_health.h"
#include "ota_report.h"
#include "ota_update.h"
#include "portal.h"
#include "provisioning.h"
#include "sim_number.h"
#include <string.h>
#include "sms_control.h"
#include "status_led.h"

static const char *TAG = "roadhog";

static void log_notification(const char *line, void *context)
{
    if (!sms_control_notification(context, line) &&
        provisioning_state() == PROVISION_CONFIGURED && strncmp(line, "+CNUM:", 6)) {
        ESP_LOGI(TAG, "Unsolicited: %s", line);
    }
}

static modem_final_t probe(modem_t *modem, const char *command, const char *prefix)
{
    modem_result_t result = {0};
    char response[MODEM_LINE_CAPACITY] = {0};
    esp_err_t error = modem_command(modem, command, prefix, 2000,
                                    response, sizeof(response), &result);
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "%s: %s", command, esp_err_to_name(error));
    }
    if (response[0]) {
        // The component appends a newline to each solicited line.
        ESP_LOGI(TAG, "%s payload: %s", command, response);
    }
    if (error == ESP_OK && result.final == MODEM_FINAL_OK && prefix && !response[0]) {
        ESP_LOGW(TAG, "%s: expected payload %s", command, prefix);
    }
    if (result.final != MODEM_FINAL_NONE) {
        ESP_LOGI(TAG, "%s final: %s", command, result.final_line);
    }
    return result.final;
}

static void cache_sim_number(modem_t *modem)
{
    char response[2 * MODEM_LINE_CAPACITY];
    char number[SIM_NUMBER_CAPACITY] = {0};
    modem_result_t result;
    if (modem_command(modem, "AT+CNUM", "+CNUM:", 2000,
                      response, sizeof(response), &result) == ESP_OK &&
        result.final == MODEM_FINAL_OK) {
        sim_number_parse(response, number);
    }
    portal_set_sim_number(number);
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool sms_ready(const sms_control_t *sms)
{
#ifdef CONFIG_ROADHOG_SMS_CONTROL
    return provisioning_state() == PROVISION_FACTORY || sms->configured;
#else
    (void)sms;
    return true;
#endif
}

static void check_boot_health(modem_lifecycle_t *lifecycle, int64_t now, bool healthy)
{
    bool previously_blocked = lifecycle->health_blocked;
    modem_lifecycle_check_health(lifecycle, now, healthy);
    if (!previously_blocked && lifecycle->health_blocked) {
        ESP_LOGE(TAG, "OTA health unresolved; PPP and OTA are blocked");
    }
}

static bool initialize_modem(const modem_config_t *config, modem_t **modem, sms_control_t *sms)
{
    esp_err_t error = *modem ? ESP_OK : modem_open(config, modem);
    if (error == ESP_OK) {
        error = modem_poll(*modem, 1000);
    }
    if (error == ESP_OK) {
        error = modem_sync_startup(*modem);
    }
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "Modem UART or command mode unavailable: %s", esp_err_to_name(error));
        return false;
    }
    modem_watch_restart(*modem);
    if (probe(*modem, "AT", NULL) != MODEM_FINAL_OK) {
        return false;
    }
    sms_control_start(sms, *modem);
    return sms_ready(sms) && modem_maintenance_ready(*modem);
}

static void modem_disconnected(modem_lifecycle_t *lifecycle, modem_t **modem, sms_control_t *sms)
{
    bool was_online = lifecycle->phase == MODEM_ONLINE;
    modem_close(*modem);
    *modem = NULL;
    sms_control_disconnect(sms);
    status_led_set_connections(false, false, false);
    portal_set_status(LTE_UNKNOWN, NULL, GPS_UNAVAILABLE);
    portal_set_sim_number("");
    int64_t now = now_ms();
    modem_lifecycle_result(lifecycle, false, now);
    if (was_online) {
        // Reattach promptly to catch the modem's next startup indication.
        lifecycle->retry_at = now;
        ESP_LOGW(TAG, "Modem offline; reconnecting UART");
    } else {
        ESP_LOGW(TAG, "Modem offline; retrying in %u seconds", MODEM_RETRY_MS / 1000);
    }
}

static bool wait_for_at_boundary(modem_t *modem)
{
    return modem_maintenance_ready(modem) ||
           (modem_poll(modem, 1000) == ESP_OK && modem_maintenance_ready(modem));
}

static bool sample_modem_status(modem_t *modem, lte_status_t *lte, gps_status_t *gps,
                                const char **data, bool *gps_running)
{
    gps_session_t session = gps_session_state(modem);
    *gps_running = session == GPS_SESSION_RUNNING ||
                   (session == GPS_SESSION_STOPPED && start_gps(modem));
    if (!wait_for_at_boundary(modem)) {
        return false;
    }

    probe(modem, "AT+CPIN?", "+CPIN:");
    *lte = read_lte_registration(modem);
    *data = lte_data_context(modem);
    gps_fix_t fix;
    *gps = *gps_running ? read_gps(modem, &fix) : GPS_UNAVAILABLE;
    if (!wait_for_at_boundary(modem)) {
        return false;
    }
    return probe(modem, "AT+CSQ", "+CSQ:") != MODEM_FINAL_NONE && wait_for_at_boundary(modem);
}

typedef struct {
    modem_lifecycle_t *lifecycle;
    const modem_config_t *config;
    bool portal_ready;
    bool network_ready;
    bool diagnostic_pending;
    int64_t diagnostic_at;
    bool lte_seen;
    lte_status_t previous_lte;
    int64_t lte_transition_ms;
    bool radio_diagnostics_pending;
    unsigned radio_diagnostics_step;
} online_service_t;

static bool poll_maintenance(modem_t **modem)
{
#ifdef CONFIG_ROADHOG_OTA_UPDATE_BENCH
    if (modem_maintenance_ready(*modem)) {
        *modem = ota_maintenance_poll(*modem);
    }
#endif
    return *modem && modem_poll(*modem, 250) == ESP_OK;
}

static bool sms_work_ready(const sms_control_t *sms)
{
    return !sms->routing_recovery && !sms->storage_pending && !sms->request_count &&
           !sms->pending_acks && !sms->pending_nacks && !sms->delivery_fault && !sms->expected_tpdu;
}

static bool service_online_modem(modem_t **modem, sms_control_t *sms, online_service_t *service)
{
#ifdef CONFIG_ROADHOG_OTA_SMS_BENCH
    ota_sms_tick();
#endif
    // Leave the owner on the same UART while a CNMA final may still arrive.
    sms_control_expire_pdu(sms);
    if (sms->resume_at && esp_timer_get_time() < sms->resume_at) {
        return poll_maintenance(modem);
    }

    lte_status_t lte;
    gps_status_t gps;
    const char *data;
    bool gps_running;
    if (!sample_modem_status(*modem, &lte, &gps, &data, &gps_running)) {
        return false;
    }
    bool registered = lte == LTE_HOME || lte == LTE_ROAMING;
    portal_set_status(lte, data, gps);
    ESP_LOGI(TAG, "LTE: %s, data context: %s, GPS: %s", lte_label(lte), data, gps_label(gps));
    int64_t transition_now = now_ms();
    if (!service->lte_seen) {
        ESP_LOGI(TAG, "LTE initial state: %s", lte_label(lte));
        service->lte_seen = true;
        service->previous_lte = lte;
        service->lte_transition_ms = transition_now;
    } else if (lte != service->previous_lte) {
        ESP_LOGW(TAG, "LTE transition: %s -> %s; previous state lasted %lld ms",
                 lte_label(service->previous_lte), lte_label(lte),
                 (long long)(transition_now - service->lte_transition_ms));
        service->previous_lte = lte;
        service->lte_transition_ms = transition_now;
        // Restart a diagnostic snapshot on the newest transition.
        service->radio_diagnostics_pending = true;
        service->radio_diagnostics_step = 0;
    }
    status_led_set_connections(true, registered, gps == GPS_FIX);

    sms_control_service(sms, *modem);
    if (provisioning_state() == PROVISION_FACTORY && registered) {
        sms_owner_verification_service(*modem);
    }
    if (sms->resume_at) {
        return poll_maintenance(modem);
    }
    if (!wait_for_at_boundary(*modem) || !sms_ready(sms)) {
        return false;
    }
    // One read-only AT query per service turn. SMS servicing and pending
    // acknowledgements take precedence; never seize the PPP-owned UART.
    if (service->radio_diagnostics_pending && sms_work_ready(sms) &&
        modem_maintenance_ready(*modem)) {
        static const struct {
            const char *command;
            const char *prefix;
        } commands[] = {
            {"AT+CEREG?", "+CEREG:"},
            {"AT+CPSI?", "+CPSI:"},
            {"AT+CGATT?", "+CGATT:"},
            {"AT+COPS?", "+COPS:"},
        };
        unsigned step = service->radio_diagnostics_step;
        if (step < sizeof(commands) / sizeof(commands[0])) {
            ESP_LOGI(TAG, "LTE transition diagnostic %u/%u",
                     step + 1, (unsigned)(sizeof(commands) / sizeof(commands[0])));
            probe(*modem, commands[step].command, commands[step].prefix);
            service->radio_diagnostics_step++;
        }
        if (service->radio_diagnostics_step == sizeof(commands) / sizeof(commands[0])) {
            service->radio_diagnostics_pending = false;
        }
    }
    bool routing_ready = !sms->routing_recovery && !sms->storage_pending;
    check_boot_health(service->lifecycle, now_ms(), gps_running && routing_ready && service->portal_ready);
    if (!service->lifecycle->health_finished || !sms_work_ready(sms)) {
        return poll_maintenance(modem);
    }

#if defined(CONFIG_ROADHOG_LTE_DIAGNOSTIC) && !defined(CONFIG_ROADHOG_OTA_UPDATE_BENCH)
    if (service->diagnostic_pending && esp_timer_get_time() >= service->diagnostic_at) {
        service->diagnostic_pending = false;
        if (registered) {
#ifdef CONFIG_ROADHOG_SMS_CONTROL
            if (!sms->configured || !sms_control_quiesce(sms, *modem)) {
                ESP_LOGW(TAG, "LTE diagnostic skipped: could not establish safe SMS storage");
                return poll_maintenance(modem);
            }
#endif
            ESP_LOGI(TAG, "LTE registration confirmed: %s", lte_label(lte));
            bool uart_reopened;
            *modem = lte_diagnostic_run(*modem, service->config, &uart_reopened);
#ifdef CONFIG_ROADHOG_SMS_CONTROL
            // Even a diagnostic that never released the UART may have switched
            // routing to storage. Restore direct routing and scan ME either way.
            if (*modem) {
                sms_control_resume(sms, *modem);
            }
#endif
            // Re-sample the restored UART before attempting a boot report.
            return *modem != NULL;
        }
        ESP_LOGW(TAG, "LTE diagnostic skipped at deadline: %s", lte_label(lte));
    }
#endif
#if defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE) && defined(CONFIG_ROADHOG_SMS_CONTROL)
    if (gps != GPS_UNAVAILABLE && registered) {
        ota_sms_report_boot(sms, *modem);
        if (!modem_maintenance_ready(*modem)) {
            return false;
        }
        if (!sms_work_ready(sms)) {
            return poll_maintenance(modem);
        }
    }
#endif
#ifdef CONFIG_ROADHOG_OTA_UPDATE_BENCH
    *modem = service->network_ready ? ota_update_poll(*modem, service->config, sms) :
                                      ota_maintenance_poll(*modem);
#endif
    return *modem && modem_poll(*modem, 5000) == ESP_OK;
}

void app_main(void)
{
    static sms_control_t sms;
#ifdef CONFIG_ROADHOG_OTA_SMS_BENCH
    ota_sms_init();
#endif
    modem_lifecycle_t lifecycle = {
        .health_deadline = now_ms() + MODEM_BOOT_HEALTH_MS,
    };
    esp_err_t led_error = status_led_start();
    if (led_error != ESP_OK) {
        ESP_LOGW(TAG, "Status LED unavailable: %s", esp_err_to_name(led_error));
    }
    provisioning_init();
    esp_err_t network_error = esp_netif_init();
    if (network_error == ESP_OK) {
        network_error = esp_event_loop_create_default();
    }
    esp_err_t portal_error = network_error == ESP_OK ? portal_init() : network_error;
    if (portal_error != ESP_OK) {
        ESP_LOGE(TAG, "Setup portal unavailable: %s", esp_err_to_name(portal_error));
    }
    const modem_config_t config = {
        .port = UART_NUM_1,
        .tx_pin = GPIO_NUM_17,
        .rx_pin = GPIO_NUM_18,
        .baud_rate = 115200,
        .on_notification = log_notification,
        .context = &sms,
    };
    modem_t *modem = NULL;
    portal_set_status(LTE_UNKNOWN, NULL, GPS_UNAVAILABLE);
    ESP_LOGI(TAG, "SIM7600 UART1 TX=17 RX=18 baud=115200");

    online_service_t online_service = {
        .lifecycle = &lifecycle,
        .config = &config,
        .portal_ready = portal_error == ESP_OK,
        .network_ready = network_error == ESP_OK,
    };
#if defined(CONFIG_ROADHOG_LTE_DIAGNOSTIC) && !defined(CONFIG_ROADHOG_OTA_UPDATE_BENCH)
    online_service.diagnostic_pending = online_service.network_ready && provisioning_apn() != NULL;
    online_service.diagnostic_at = esp_timer_get_time() + CONFIG_ROADHOG_LTE_DELAY * 1000000LL;
    if (online_service.diagnostic_pending) {
        ESP_LOGI(TAG, "LTE diagnostic scheduled in %d seconds", CONFIG_ROADHOG_LTE_DELAY);
    } else {
        ESP_LOGE(TAG, "LTE diagnostic unavailable: network or provisioning is not ready");
    }
#endif

    for (;;) {
        int64_t now = now_ms();
        if (lifecycle.phase != MODEM_ONLINE || now >= lifecycle.health_deadline) {
            check_boot_health(&lifecycle, now, false);
        }
        if (lifecycle.phase != MODEM_ONLINE) {
#ifdef CONFIG_ROADHOG_OTA_SMS_BENCH
            ota_sms_tick();
#endif
#ifdef CONFIG_ROADHOG_LTE_DIAGNOSTIC
            if (lte_session_owns_uart()) {
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
#endif
            if (!modem_lifecycle_begin(&lifecycle, now)) {
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
            bool online = initialize_modem(&config, &modem, &sms);
            if (sms.users_store && !portal_bound_sms()) {
                portal_bind_sms(&sms);
            }
            now = now_ms();
            check_boot_health(&lifecycle, now, false);
            if (!online) {
                if (modem_reconnect_pending(modem)) {
                    // Keep listening across backoff so a late final or RDY is
                    // not lost while the UART driver is absent.
                    modem_lifecycle_result(&lifecycle, false, now);
                } else {
                    modem_disconnected(&lifecycle, &modem, &sms);
                }
                continue;
            }
            modem_lifecycle_result(&lifecycle, true, now);
            ESP_LOGI(TAG, "Modem online; SMS ready");
            cache_sim_number(modem);
        }

        if (!service_online_modem(&modem, &sms, &online_service)) {
            modem_disconnected(&lifecycle, &modem, &sms);
        }
    }
}
