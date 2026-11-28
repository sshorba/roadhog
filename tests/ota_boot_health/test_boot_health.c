#include <assert.h>
#include <stddef.h>

#include "bootloader_common.h"
#include "esp_ota_ops.h"
#include "esp_image_format.h"
#include "ota_boot_health.h"

static const esp_partition_t slot_a = {.subtype = ESP_PARTITION_SUBTYPE_APP_OTA_0, .label = "ota_0", .address = 0x10000};
static const esp_partition_t slot_b = {.subtype = ESP_PARTITION_SUBTYPE_APP_OTA_1, .label = "ota_1", .address = 0x410000};
static const esp_partition_t metadata = {.erase_size = 4096};
static const esp_partition_t *running;
static const esp_partition_t *selected_override;
static esp_ota_img_states_t running_state;
static esp_err_t running_status;
static esp_err_t peer_status;
static esp_err_t mark_status;
static esp_err_t select_status;
static bool fallback;
static ota_health_state_t health;
static unsigned reads, marks, rollbacks, selections, restarts;

static void reset_fixture(void)
{
    health = (ota_health_state_t){0};
    running = &slot_b;
    selected_override = NULL;
    running_state = ESP_OTA_IMG_PENDING_VERIFY;
    running_status = ESP_OK;
    peer_status = ESP_ERR_NOT_FOUND;
    mark_status = select_status = ESP_OK;
    fallback = true;
    reads = marks = rollbacks = selections = restarts = 0;
}

const esp_partition_t *esp_ota_get_running_partition(void)
{
    return running;
}

const esp_partition_t *esp_ota_get_boot_partition(void)
{
    return selected_override ? selected_override : running;
}

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(label == NULL);
    if (type == ESP_PARTITION_TYPE_DATA) {
        assert(subtype == ESP_PARTITION_SUBTYPE_DATA_OTA);
        return &metadata;
    }
    assert(type == ESP_PARTITION_TYPE_APP && (subtype == slot_a.subtype || subtype == slot_b.subtype));
    return subtype == slot_a.subtype ? &slot_a : &slot_b;
}

esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition, esp_ota_img_states_t *state)
{
    reads++;
    if (partition == running) {
        *state = running_state;
        return running_status;
    }
    if (partition == &slot_a) {
        *state = ESP_OTA_IMG_VALID;
        return fallback ? ESP_OK : ESP_ERR_NOT_FOUND;
    }
    assert(partition == &slot_b);
    *state = ESP_OTA_IMG_INVALID;
    return peer_status;
}

uint8_t esp_ota_get_app_partition_count(void) { return 2; }

esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset, void *data, size_t size)
{
    assert(partition == &metadata && size == sizeof(esp_ota_select_entry_t));
    assert(offset == 0 || offset == metadata.erase_size);
    esp_ota_select_entry_t *record = data;
    *record = (esp_ota_select_entry_t){
        .ota_seq = offset ? 2 : 1,
        .ota_state = offset ? running_state : fallback ? ESP_OTA_IMG_VALID : ESP_OTA_IMG_INVALID,
    };
    return ESP_OK;
}

bool bootloader_common_ota_select_valid(const esp_ota_select_entry_t *record)
{
    return record->ota_state == ESP_OTA_IMG_VALID;
}

int bootloader_common_get_active_otadata(esp_ota_select_entry_t *records)
{
    assert(running == &slot_b && records[1].ota_state == ESP_OTA_IMG_PENDING_VERIFY);
    return 1;
}

esp_err_t esp_ota_mark_app_valid_cancel_rollback(void)
{
    marks++;
    if (mark_status == ESP_OK) {
        running_state = ESP_OTA_IMG_VALID;
    }
    return mark_status;
}

esp_err_t esp_ota_mark_app_invalid_rollback(void)
{
    rollbacks++;
    return ESP_FAIL;
}

esp_err_t esp_ota_set_boot_partition(const esp_partition_t *partition)
{
    assert(partition == &slot_b);
    selections++;
    return select_status;
}

esp_err_t esp_image_verify(int mode, const esp_partition_pos_t *position,
                           esp_image_metadata_t *image)
{
    assert(fallback && mode == ESP_IMAGE_VERIFY_SILENT && image);
    assert(position->offset == slot_a.address && position->size == slot_a.size);
    return ESP_OK;
}

void esp_restart(void)
{
    restarts++;
}

int main(void)
{
    reset_fixture();
    ota_boot_health_finish(&health, true, false);
#if !defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE)
    assert(reads == 0 && marks == 0 && rollbacks == 0);
    return 0;
#elif defined(CONFIG_ROADHOG_OTA_BENCH_REJECT_PENDING)
    assert(marks == 0 && rollbacks == 1);
#else
    assert(marks == 1 && rollbacks == 0);
#endif

    reset_fixture();
    ota_boot_health_finish(&health, false, true);
    assert(marks == 0 && rollbacks == 1);

    reset_fixture();
    fallback = false;
    assert(ota_boot_health_finish(&health, false, true) == OTA_HEALTH_RETRY);
    assert(marks == 0 && rollbacks == 0);

    reset_fixture();
    running = &slot_a;
    running_state = ESP_OTA_IMG_VALID;
    ota_boot_health_finish(&health, false, true);
    assert(marks == 0 && rollbacks == 0 && selections == 0);

    reset_fixture();
    running_status = ESP_ERR_NOT_SUPPORTED;
    ota_boot_health_finish(&health, true, false);
    assert(marks == 0 && rollbacks == 0 && selections == 0);

    reset_fixture();
    running_status = ESP_FAIL;
    ota_boot_health_finish(&health, true, false);
    assert(marks == 0 && rollbacks == 0 && selections == 0);

#if defined(CONFIG_ROADHOG_OTA_BENCH_BOOT_PEER)
    reset_fixture();
    running = &slot_a;
    mark_status = ESP_FAIL;
    ota_boot_health_finish(&health, true, false);
    assert(marks == 1 && selections == 0 && restarts == 0);

    reset_fixture();
    running = &slot_a;
    running_state = ESP_OTA_IMG_VALID;
    ota_boot_health_finish(&health, true, false);
    assert(marks == 0 && selections == 1 && restarts == 1);

    reset_fixture();
    running = &slot_a;
    running_status = ESP_ERR_NOT_FOUND;
    ota_boot_health_finish(&health, true, false);
    assert(marks == 0 && selections == 0 && restarts == 0);

    reset_fixture();
    running = &slot_a;
    running_state = ESP_OTA_IMG_VALID;
    selected_override = &slot_b;
    ota_boot_health_finish(&health, true, false);
    assert(selections == 0 && restarts == 0);

    // Returning to A after B was invalidated must not select B again.
    reset_fixture();
    running = &slot_a;
    running_state = ESP_OTA_IMG_VALID;
    peer_status = ESP_OK;
    ota_boot_health_finish(&health, true, false);
    assert(selections == 0 && restarts == 0);

    reset_fixture();
    running = &slot_a;
    running_state = ESP_OTA_IMG_VALID;
    select_status = ESP_FAIL;
    ota_boot_health_finish(&health, true, false);
    assert(selections == 1 && restarts == 0);
#endif
}
