#pragma once

#include "esp_ota_ops.h"

typedef struct {
    uint32_t ota_seq;
    uint8_t seq_label[20];
    uint32_t ota_state, crc;
} esp_ota_select_entry_t;

bool bootloader_common_ota_select_valid(const esp_ota_select_entry_t *record);
int bootloader_common_get_active_otadata(esp_ota_select_entry_t *records);
