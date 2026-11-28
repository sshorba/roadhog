/* Device adapters around the production application service iteration. */
enum { PROVISION_FACTORY, PROVISION_CONFIGURED };
static int provisioning_state(void) { return PROVISION_CONFIGURED; }
static void sms_owner_verification_service(modem_t *modem) { (void)modem; abort(); }

typedef enum { LTE_UNKNOWN, LTE_SEARCHING, LTE_HOME, LTE_ROAMING } lte_status_t;
typedef enum { GPS_UNAVAILABLE, GPS_NO_FIX, GPS_FIX } gps_status_t;
static const char *lte_label(lte_status_t lte) { return lte == LTE_HOME ? "Registered" : "Other"; }
static const char *gps_label(gps_status_t gps) { return gps == GPS_FIX ? "Fix" : "Other"; }
static void portal_set_status(lte_status_t lte, const char *data, gps_status_t gps)
{
    (void)lte;
    (void)data;
    (void)gps;
}
static void portal_set_sim_number(const char *number) { assert(!*number); }
static void status_led_set_connections(bool modem, bool registered, bool fix)
{
    (void)modem;
    (void)registered;
    (void)fix;
}

static bool wait_for_at_boundary(modem_t *modem) { return modem_maintenance_ready(modem); }
static bool sample_modem_status(modem_t *modem, lte_status_t *lte, gps_status_t *gps,
                                const char **data, bool *gps_running)
{
    if (inject_modem_fault || !wait_for_at_boundary(modem)) {
        return false;
    }
    sampled_uart = uart_opens;
    sampled_registered = fixture_registered;
    sampled_gnss = fixture_gnss;
    *lte = fixture_registered ? LTE_HOME : LTE_SEARCHING;
    *data = "Inactive";
    *gps = fixture_gnss ? GPS_FIX : GPS_UNAVAILABLE;
    *gps_running = fixture_gnss;
    return true;
}
static esp_err_t modem_sync_startup(modem_t *modem)
{
    assert(modem && uart_open);
    at_ready = true;
    return ESP_OK;
}
static int probe(modem_t *modem, const char *command, const char *prefix)
{
    assert(modem && at_ready && !strcmp(command, "AT") && !prefix);
    return MODEM_FINAL_OK;
}

static int bootloader_common_get_active_otadata(esp_ota_select_entry_t *records)
{
    assert(running == &slot_b && records[1].ota_state == (uint32_t)running_state);
    return 1;
}
static bool bootloader_common_ota_select_valid(const esp_ota_select_entry_t *record)
{
    return record->ota_state == ESP_OTA_IMG_VALID;
}
static esp_err_t esp_image_verify(int mode, const esp_partition_pos_t *position,
                                 esp_image_metadata_t *image)
{
    assert(mode == ESP_IMAGE_VERIFY_SILENT && image &&
           position->offset == slot_a.address && position->size == slot_a.size);
    return ESP_OK;
}
static esp_err_t esp_ota_mark_app_valid_cancel_rollback(void)
{
    assert(running_state == ESP_OTA_IMG_PENDING_VERIFY);
    running_state = ESP_OTA_IMG_VALID;
    return ESP_OK;
}
static esp_err_t esp_ota_mark_app_invalid_rollback(void)
{
    assert(running == selected && running_state == ESP_OTA_IMG_PENDING_VERIFY);
    running_state = ESP_OTA_IMG_INVALID;
    selected = &slot_a;
    return ESP_OK;
}

#define TAG HEALTH_TAG
#include "ota_boot_health.inc"
#undef TAG
#include "modem_lifecycle.inc"
#define TAG "service-loop"
#define sms_ready service_sms_ready
#ifdef FIXTURE_LTE_DIAGNOSTIC_ONLY
#undef CONFIG_ROADHOG_OTA_UPDATE_BENCH
#undef CONFIG_ROADHOG_OTA_SMS_BENCH
#define CONFIG_ROADHOG_LTE_DIAGNOSTIC 1
#endif
#include "service_loop.inc"
#undef sms_ready
#undef TAG
