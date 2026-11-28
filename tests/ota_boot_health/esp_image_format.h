#pragma once

#include "esp_ota_ops.h"

typedef struct { uint32_t offset, size; } esp_partition_pos_t;
typedef struct { int unused; } esp_image_metadata_t;
enum { ESP_IMAGE_VERIFY, ESP_IMAGE_VERIFY_SILENT };
esp_err_t esp_image_verify(int mode, const esp_partition_pos_t *position,
                           esp_image_metadata_t *image);
