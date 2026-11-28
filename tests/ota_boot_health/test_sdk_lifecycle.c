#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "bootloader_common.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_image_format.h"

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define OTA_SLOT(subtype) ((subtype) & 0x0f)

enum { FACTORY_INDEX = -1, INVALID_INDEX = -99, FLASH_SECTOR_SIZE = 4096 };
enum { slot_a, slot_b, slot_count };

typedef struct {
    esp_partition_pos_t ota_info, factory;
    unsigned app_count;
} bootloader_state_t;
static const char *TAG = "ota-sdk-test";
static const esp_partition_t apps[slot_count] = {
    {ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "ota_0", 0x10000, 0x400000, FLASH_SECTOR_SIZE},
    {ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, "ota_1", 0x410000, 0x400000, FLASH_SECTOR_SIZE},
};
static const esp_partition_t metadata = {
    ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, "otadata", 0x810000,
    2 * FLASH_SECTOR_SIZE, FLASH_SECTOR_SIZE,
};
static const bootloader_state_t layout = {
    .ota_info = {0x810000, 2 * FLASH_SECTOR_SIZE},
    .app_count = slot_count,
};
static uint8_t sectors[2 * FLASH_SECTOR_SIZE];
static const esp_partition_t *running;
static bool ota_has_initial_contents;
static bool bootloader_write_fails;
static bool metadata_erase_fails, metadata_write_fails;
static unsigned restarts, image_verifications;
static bool fallback_image_bad, metadata_read_fails;
static unsigned verified_image_slot = slot_a;

#include "ota_boot_health.h"
ota_health_result_t selector_finish(ota_health_state_t *health, bool healthy, bool expired);
ota_health_result_t reject_finish(ota_health_state_t *health, bool healthy, bool expired);

const esp_partition_t *esp_ota_get_running_partition(void)
{
    return running;
}

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(label == NULL);
    for (unsigned i = 0; i < slot_count; i++) {
        if (apps[i].type == type && apps[i].subtype == subtype) {
            return &apps[i];
        }
    }
    return type == metadata.type && subtype == metadata.subtype ? &metadata : NULL;
}

static bool is_ota_partition(const esp_partition_t *partition)
{
    return partition == &apps[slot_a] || partition == &apps[slot_b];
}

static const esp_partition_t *find_default_boot_partition(void)
{
    return &apps[slot_a];
}

uint8_t esp_ota_get_app_partition_count(void)
{
    return slot_count;
}

static esp_err_t image_validate(const esp_partition_t *partition, int mode)
{
    (void)mode;
    // Both staged test images are loadable. The failure is at app startup.
    return is_ota_partition(partition) ? ESP_OK : ESP_FAIL;
}

static esp_err_t bootloader_common_read_otadata(const esp_partition_pos_t *partition,
                                               esp_ota_select_entry_t entries[2])
{
    assert(partition->offset == metadata.address);
    memcpy(&entries[0], sectors, sizeof(entries[0]));
    memcpy(&entries[1], sectors + FLASH_SECTOR_SIZE, sizeof(entries[1]));
    return ESP_OK;
}

static const esp_partition_t *read_otadata(esp_ota_select_entry_t entries[2])
{
    if (metadata_read_fails) {
        return NULL;
    }
    bootloader_common_read_otadata(&layout.ota_info, entries);
    return &metadata;
}

static bool peer_read_fails;
static size_t peer_read_offset;

esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset, void *data, size_t size)
{
    assert(partition == &metadata && offset + size <= sizeof(sectors));
    if (peer_read_fails && offset == peer_read_offset) {
        return ESP_FAIL;
    }
    memcpy(data, sectors + offset, size);
    return ESP_OK;
}

static esp_err_t esp_partition_erase_range(const esp_partition_t *partition, size_t offset, size_t size)
{
    assert(partition == &metadata && offset + size <= sizeof(sectors));
    if (metadata_erase_fails) {
        assert(offset == FLASH_SECTOR_SIZE);
        return ESP_FAIL;
    }
    memset(sectors + offset, 0xff, size);
    return ESP_OK;
}

static esp_err_t esp_partition_write(const esp_partition_t *partition, size_t offset,
                                     const void *entry, size_t size)
{
    assert(partition == &metadata && offset + size <= sizeof(sectors));
    if (metadata_write_fails) {
        assert(offset == FLASH_SECTOR_SIZE && size == sizeof(esp_ota_select_entry_t));
        // Simulate a torn write that leaves the candidate CRC erased.
        memcpy(sectors + offset, entry, offsetof(esp_ota_select_entry_t, crc));
        return ESP_FAIL;
    }
    memcpy(sectors + offset, entry, size);
    return ESP_OK;
}

static bool esp_efuse_is_flash_encryption_enabled(void)
{
    return false;
}

static esp_err_t write_otadata(esp_ota_select_entry_t *entry, uint32_t address, bool encrypted)
{
    assert(!encrypted);
    if (bootloader_write_fails) {
        return ESP_FAIL;
    }
    size_t offset = address - metadata.address;
    esp_partition_erase_range(&metadata, offset, FLASH_SECTOR_SIZE);
    return esp_partition_write(&metadata, offset, entry, sizeof(*entry));
}

static uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *bytes, size_t length)
{
    crc = ~crc;
    while (length--) {
        crc ^= *bytes++;
        for (unsigned bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
        }
    }
    return ~crc;
}

esp_err_t esp_image_verify(int mode, const esp_partition_pos_t *position,
                           esp_image_metadata_t *image)
{
    assert(mode == ESP_IMAGE_VERIFY_SILENT && image);
    assert(position->offset == apps[verified_image_slot].address &&
           position->size == apps[verified_image_slot].size);
    ++image_verifications;
    return fallback_image_bad ? ESP_FAIL : ESP_OK;
}

void esp_restart(void)
{
    restarts++;
}

#include "sdk_ota_functions.inc"

static void boot_slot(int expected)
{
    int selected = bootloader_utility_get_selected_boot_partition(&layout);
    assert(selected == expected);
    // The real loader calls this only after loading a valid image.
    set_actual_ota_seq(&layout, selected);
    running = &apps[selected];
}

static void expect_state(unsigned slot, esp_ota_img_states_t expected)
{
    esp_ota_img_states_t state;
    assert(esp_ota_get_state_partition(&apps[slot], &state) == ESP_OK);
    assert(state == expected);
}

static void test_torn_candidate_write(bool accept)
{
    ota_health_state_t health = {0};
    ota_health_state_t fresh = {0};
    uint8_t before[sizeof(sectors)];
    memcpy(before, sectors, sizeof(before));
    unsigned previous_restarts = restarts;
    metadata_write_fails = true;
    assert(selector_finish(&health, accept, !accept) == OTA_HEALTH_RETRY);
    metadata_write_fails = false;
    esp_ota_img_states_t state;
    assert(health.candidate_write_attempted && running == &apps[slot_b]);
    assert(esp_ota_get_state_partition(running, &state) == ESP_ERR_NOT_FOUND);
    assert(!memcmp(before, sectors, FLASH_SECTOR_SIZE));
    assert(esp_ota_get_boot_partition() == &apps[slot_a]);
    expect_state(slot_a, ESP_OTA_IMG_VALID);

    assert(selector_finish(&fresh, true, true) == OTA_HEALTH_RETRY);
    metadata_read_fails = true;
    assert(selector_finish(&health, true, true) == OTA_HEALTH_RETRY);
    metadata_read_fails = false;
    esp_ota_select_entry_t fallback_record;
    memcpy(&fallback_record, sectors, sizeof(fallback_record));
    fallback_record.ota_state = ESP_OTA_IMG_NEW;
    memcpy(sectors, &fallback_record, sizeof(fallback_record));
    assert(esp_ota_get_boot_partition() == &apps[slot_a]);
    assert(selector_finish(&health, true, true) == OTA_HEALTH_RETRY);
    memcpy(sectors, before, FLASH_SECTOR_SIZE);
    fallback_image_bad = true;
    assert(selector_finish(&health, true, true) == OTA_HEALTH_RETRY);
    assert(restarts == previous_restarts);
    fallback_image_bad = false;
    assert(selector_finish(&health, true, true) == OTA_HEALTH_ROLLBACK);
    assert(restarts == previous_restarts + 1);
    assert(esp_ota_get_state_partition(running, &state) == ESP_ERR_NOT_FOUND);
    assert(bootloader_utility_get_selected_boot_partition(&layout) == slot_a);
    memcpy(sectors, before, sizeof(before));
}

static void expect_fresh_rejection_blocked(unsigned candidate)
{
    ota_health_state_t fresh = {0};
    uint8_t before[sizeof(sectors)];
    memcpy(before, sectors, sizeof(before));
    unsigned previous_restarts = restarts;
    expect_state(candidate, ESP_OTA_IMG_PENDING_VERIFY);
    assert(esp_ota_get_boot_partition() == &apps[candidate]);
    assert(selector_finish(&fresh, false, true) == OTA_HEALTH_RETRY);
    assert(!fresh.candidate_write_attempted && restarts == previous_restarts);
    assert(!memcmp(before, sectors, sizeof(before)));
    expect_state(candidate, ESP_OTA_IMG_PENDING_VERIFY);
    assert(esp_ota_get_boot_partition() == &apps[candidate]);
}

static void test_prevalidation_blocks_unsafe_peer(unsigned candidate, size_t peer_offset)
{
    esp_ota_select_entry_t valid_record, changed;
    uint8_t *peer = sectors + peer_offset;
    memcpy(&valid_record, peer, sizeof(valid_record));
    changed = valid_record;
    changed.ota_state = ESP_OTA_IMG_NEW;
    memcpy(peer, &changed, sizeof(changed));
    assert(esp_ota_check_rollback_is_possible()); // SDK eligibility is weaker.
    expect_fresh_rejection_blocked(candidate);

    changed.ota_state = ESP_OTA_IMG_INVALID;
    memcpy(peer, &changed, sizeof(changed));
    expect_fresh_rejection_blocked(candidate);

    memset(peer, 0xff, sizeof(changed));
    expect_fresh_rejection_blocked(candidate);

    changed = valid_record;
    changed.crc ^= 1;
    memcpy(peer, &changed, sizeof(changed));
    expect_fresh_rejection_blocked(candidate);

    memcpy(peer, &valid_record, sizeof(valid_record));
    peer_read_offset = peer_offset;
    peer_read_fails = true;
    expect_fresh_rejection_blocked(candidate);
    peer_read_fails = false;

    fallback_image_bad = true;
    expect_fresh_rejection_blocked(candidate);
    fallback_image_bad = false;
}

static void test_invalid_candidate_fallback(void)
{
    ota_health_state_t fresh = {0};
    unsigned previous_restarts = restarts;
    unsigned previous_verifications = image_verifications;
    // Discover INVALID on a later poll, without trusting an earlier decision.
    assert(esp_ota_mark_app_invalid_rollback() == ESP_OK);
    expect_state(slot_b, ESP_OTA_IMG_INVALID);
    assert(running == &apps[slot_b]);

    esp_ota_select_entry_t valid_record, nonvalid_record;
    memcpy(&valid_record, sectors, sizeof(valid_record));
    nonvalid_record = valid_record;
    nonvalid_record.ota_state = ESP_OTA_IMG_NEW;
    memcpy(sectors, &nonvalid_record, sizeof(nonvalid_record));
    assert(esp_ota_get_boot_partition() == &apps[slot_a]);
    assert(selector_finish(&fresh, true, true) == OTA_HEALTH_RETRY);
    assert(restarts == previous_restarts && image_verifications == previous_verifications);
    expect_state(slot_b, ESP_OTA_IMG_INVALID);

    memcpy(sectors, &valid_record, sizeof(valid_record));
    expect_state(slot_a, ESP_OTA_IMG_VALID);
    fallback_image_bad = true;
    assert(selector_finish(&fresh, true, true) == OTA_HEALTH_RETRY);
    assert(restarts == previous_restarts && image_verifications == previous_verifications + 1);
    expect_state(slot_b, ESP_OTA_IMG_INVALID);

    fallback_image_bad = false;
    assert(selector_finish(&fresh, true, true) == OTA_HEALTH_ROLLBACK);
    assert(restarts == previous_restarts + 1 && image_verifications == previous_verifications + 2);
    assert(!fresh.candidate_write_attempted);
    expect_state(slot_b, ESP_OTA_IMG_INVALID);
}

static void write_fixture_record(size_t offset, uint32_t sequence, esp_ota_img_states_t state)
{
    esp_ota_select_entry_t record = {.ota_seq = sequence, .ota_state = state};
    record.crc = bootloader_common_ota_select_crc(&record);
    memcpy(sectors + offset, &record, sizeof(record));
}

static void test_both_directions_and_duplicate_records(void)
{
    for (unsigned candidate = slot_a; candidate <= slot_b; ++candidate) {
        unsigned peer = candidate ^ 1;
        uint32_t candidate_sequence = 3 + candidate;
        running = &apps[candidate];
        verified_image_slot = peer;
        write_fixture_record(0, candidate_sequence, ESP_OTA_IMG_PENDING_VERIFY);
        write_fixture_record(FLASH_SECTOR_SIZE, candidate_sequence - 2, ESP_OTA_IMG_VALID);

        // Both records are CRC-valid, but a second record for the running app
        // is not the distinct fallback required to make invalidation safe.
        esp_ota_select_entry_t records[2];
        assert(read_otadata(records) && bootloader_common_ota_select_valid(&records[0]) &&
               bootloader_common_ota_select_valid(&records[1]));
        assert(esp_ota_check_rollback_is_possible());
        expect_fresh_rejection_blocked(candidate);

        write_fixture_record(FLASH_SECTOR_SIZE, candidate_sequence - 1, ESP_OTA_IMG_VALID);
        test_prevalidation_blocks_unsafe_peer(candidate, FLASH_SECTOR_SIZE);
        unsigned previous_restarts = restarts;
        ota_health_state_t fresh = {0};
        assert(selector_finish(&fresh, false, true) == OTA_HEALTH_ROLLBACK);
        expect_state(candidate, ESP_OTA_IMG_INVALID);
        expect_state(peer, ESP_OTA_IMG_VALID);
        assert(restarts == previous_restarts + 1 && esp_ota_get_boot_partition() == &apps[peer]);
        assert(bootloader_utility_get_selected_boot_partition(&layout) == (int)peer);
    }
}

int main(void)
{
    ota_health_state_t health = {0};
    memset(sectors, 0xff, sizeof(sectors));
    esp_ota_img_states_t state;
    assert(esp_ota_get_state_partition(&apps[slot_a], &state) == ESP_ERR_NOT_FOUND);

    // An unsuccessful metadata write can still let A execute. Never arm B.
    bootloader_write_fails = true;
    boot_slot(slot_a);
    assert(esp_ota_get_state_partition(running, &state) == ESP_ERR_NOT_FOUND);
    selector_finish(&health, true, false);
    assert(restarts == 0);
    assert(esp_ota_get_state_partition(&apps[slot_b], &state) == ESP_ERR_NOT_FOUND);

    bootloader_write_fails = false;
    boot_slot(slot_a);
    expect_state(slot_a, ESP_OTA_IMG_VALID);
    assert(esp_ota_get_boot_partition() == running);
    selector_finish(&health, false, false);
    assert(restarts == 0);

    uint8_t before[sizeof(sectors)];
    memcpy(before, sectors, sizeof(before));
    metadata_erase_fails = true;
    assert(esp_ota_set_boot_partition(&apps[slot_b]) == ESP_FAIL);
    assert(!memcmp(before, sectors, sizeof(sectors)));
    assert(esp_ota_get_boot_partition() == running);
    metadata_erase_fails = false;

    metadata_write_fails = true;
    assert(esp_ota_set_boot_partition(&apps[slot_b]) == ESP_FAIL);
    assert(!memcmp(before, sectors, FLASH_SECTOR_SIZE));
    assert(memcmp(before + FLASH_SECTOR_SIZE, sectors + FLASH_SECTOR_SIZE, FLASH_SECTOR_SIZE));
    assert(esp_ota_get_boot_partition() == running);
    assert(bootloader_utility_get_selected_boot_partition(&layout) == slot_a);
    expect_state(slot_a, ESP_OTA_IMG_VALID);
    metadata_write_fails = false;

    selector_finish(&health, true, false);
    assert(restarts == 1);
    expect_state(slot_a, ESP_OTA_IMG_VALID);
    expect_state(slot_b, ESP_OTA_IMG_NEW);

    boot_slot(slot_b);
    expect_state(slot_b, ESP_OTA_IMG_PENDING_VERIFY);
    assert(esp_ota_check_rollback_is_possible());
    test_prevalidation_blocks_unsafe_peer(slot_b, 0);
    assert(image_verifications == 1);
    test_torn_candidate_write(true);
    test_torn_candidate_write(false);
    assert(image_verifications == 6);
    memcpy(before, sectors, sizeof(before));
    test_invalid_candidate_fallback();
    memcpy(sectors, before, sizeof(before));
    assert(reject_finish(&health, true, false) == OTA_HEALTH_ROLLBACK);
    assert(restarts == 5 && image_verifications == 10);
    assert(!memcmp(before, sectors, FLASH_SECTOR_SIZE));
    assert(esp_ota_get_boot_partition() == &apps[slot_a]);
    expect_state(slot_b, ESP_OTA_IMG_INVALID);

    boot_slot(slot_a);
    expect_state(slot_a, ESP_OTA_IMG_VALID);
    selector_finish(&health, true, false);
    assert(restarts == 5);
    test_both_directions_and_duplicate_records();
    puts("ESP-IDF 6.1.1 host lifecycle: both rollback directions, duplicate slot records, and peer/current record faults");
}
